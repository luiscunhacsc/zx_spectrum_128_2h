/*
 * ZX Spectrum 48K / 128K Emulator
 * Author: Luís Simões da Cunha
 * License: MIT
 */

#ifndef _WIN32
#define _DEFAULT_SOURCE
#define _XOPEN_SOURCE 700
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdbool.h>
#include <ctype.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <limits.h>
#endif

#ifdef ZX_WIN32_CUSTOM_MAIN
#define SDL_MAIN_HANDLED
#endif
#include <SDL2/SDL.h>
#include "z80.h"
#include "ay8912.h"

/* Display & Audio Constants */
#define SCREEN_W              256
#define SCREEN_H              192
#define BORDER_PX             32
#define TOTAL_W               (SCREEN_W + BORDER_PX * 2)
#define TOTAL_H               (SCREEN_H + BORDER_PX * 2)
/*
 * Authentic PAL CRT Pixel Aspect Ratio (PAR = pixel_width / pixel_height).
 * ITU-R BT.601 625-line PAL 4:3 progressive square-pixel rate: 14.75 MHz / 2 = 7.375 MHz.
 *   48K  ULA dot clock: 14.000000 MHz / 2   = 7.000000 MHz -> PAR = 59/56 (~1.05357)
 *   128K ULA dot clock: 17.734475 MHz / 2.5 = 7.093790 MHz -> PAR ~ 1.03964
 */
#define PAL_SQUARE_PIXEL_HZ   7375000.0
#define ZX48_PIXEL_CLOCK_HZ   7000000.0
#define ZX128_PIXEL_CLOCK_HZ  7093790.0
#define ZX48_PIXEL_ASPECT     (PAL_SQUARE_PIXEL_HZ / ZX48_PIXEL_CLOCK_HZ)
#define ZX128_PIXEL_ASPECT    (PAL_SQUARE_PIXEL_HZ / ZX128_PIXEL_CLOCK_HZ)
#define MAX_PRESCALE_FACTOR   12
#define SAMPLE_RATE           44100
#define SAMPLES_PER_FRAME     (SAMPLE_RATE / 50)

/* Grundig TV CRT overlay geometry (normalized to assets/tv_grundig.bmp 936x624) */
#define TV_CRT_CX_NORM        (374.5 / 936.0)
#define TV_CRT_CY_NORM        (323.5 / 624.0)
#define TV_CRT_W_NORM         (610.0 / 936.0)
#define TV_CRT_H_NORM         (462.0 / 624.0)

/* OSD Menu Resolution (80x60 character cells using 8x8 ROM font) */
#define OSD_W             640
#define OSD_H             480
#define MAX_PATH_BYTES    1024
#define MAX_MENU_ITEMS    512
#define MENU_VISIBLE_ROWS 18

typedef enum {
    MODEL_48K  = 0,
    MODEL_128K = 1
} zx_model_t;

typedef enum {
    UI_NONE     = 0,
    UI_MENU_F5  = 1,
    UI_KEYB_F8  = 2
} ui_mode_t;

typedef enum {
    ENTRY_DIR = 0,
    ENTRY_TAP = 1,
    ENTRY_SNA = 2,
    ENTRY_Z80 = 3
} entry_kind_t;

typedef struct {
    char         name[256];
    char         full_path[MAX_PATH_BYTES];
    entry_kind_t kind;
} menu_entry_t;

typedef struct {
    char         current_dir[MAX_PATH_BYTES];
    menu_entry_t items[MAX_MENU_ITEMS];
    int          count;
    int          program_count;
    int          selected;
    int          scroll;
    char         status_msg[128];
} program_menu_t;

typedef struct {
    bool key_matrix[8][5];
    bool lshift, rshift;
    bool lctrl, rctrl;
    bool tab_ext;
    bool backspace;
    bool left, down, up, right;
    bool comma, period, semicolon;
} zx_kbd_state_t;

typedef struct {
    z80_t          cpu;
    ay8912_t       ay;
    zx_model_t     model;
    uint32_t       tstates_per_frame;

    /* Available ROM images */
    uint8_t        rom48[16384];
    uint8_t        rom128[2][16384];
    bool           has_rom48;
    bool           has_rom128;

    /* Active Memory: 2 x 16KB ROM slots + 8 x 16KB RAM Banks */
    uint8_t        rom[2][16384];
    uint8_t        ram[8][16384];

    /* 0x7FFD Paging State */
    uint8_t        ram_bank;
    bool           shadow_screen;
    uint8_t        rom_bank;
    bool           paging_locked;

    /* ULA State */
    uint8_t        border_color;
    uint8_t        speaker_level;
    uint8_t        key_rows[8];
    zx_kbd_state_t kbd;
    uint32_t       frame_counter;

    /* Audio Buffer */
    int16_t        audio_buf[SAMPLES_PER_FRAME];
    uint32_t       audio_pos;

    /* .TAP Tape State */
    uint8_t       *tap_data;
    size_t         tap_size;
    size_t         tap_pos;
    uint32_t       tap_blocks_loaded;
    bool           tap_trap_fired;
} zx_t;

static const uint32_t zx_palette[16] = {
    0xFF000000, 0xFF0000D7, 0xFFD70000, 0xFFD700D7,
    0xFF00D700, 0xFF00D7D7, 0xFFD7D700, 0xFFD7D7D7,
    0xFF000000, 0xFF0000FF, 0xFFFF0000, 0xFFFF00FF,
    0xFF00FF00, 0xFF00FFFF, 0xFFFFFF00, 0xFFFFFFFF
};

static int str_icmp(const char *a, const char *b) {
    while (*a && *b) {
        int d = tolower((unsigned char)*a) - tolower((unsigned char)*b);
        if (d != 0) return d;
        a++; b++;
    }
    return tolower((unsigned char)*a) - tolower((unsigned char)*b);
}

/* --- Cross-Platform UTF-8 File & Directory Helpers --- */

#ifdef _WIN32
static void enable_win32_dpi_awareness(void) {
    /* Request Per-Monitor V2 DPI awareness (Win10 1703+) so fullscreen uses true physical pixels */
    HMODULE user32 = GetModuleHandleA("user32.dll");
    if (!user32) return;

    typedef BOOL (WINAPI *set_dpi_ctx_fn)(void *);
    set_dpi_ctx_fn set_ctx =
        (set_dpi_ctx_fn)(void *)GetProcAddress(user32, "SetProcessDpiAwarenessContext");
    if (set_ctx && set_ctx((void *)(intptr_t)-4)) {
        return;
    }

    typedef BOOL (WINAPI *set_dpi_aware_fn)(void);
    set_dpi_aware_fn set_aware =
        (set_dpi_aware_fn)(void *)GetProcAddress(user32, "SetProcessDPIAware");
    if (set_aware) {
        set_aware();
    }
}

static bool win32_to_wide(const char *src, wchar_t *dst, int dst_cap) {
    if (!src || dst_cap <= 0) return false;
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, src, -1, dst, dst_cap);
    if (n > 0) return true;
    n = MultiByteToWideChar(CP_ACP, 0, src, -1, dst, dst_cap);
    return n > 0;
}

static bool win32_to_utf8(const wchar_t *src, char *dst, int dst_cap) {
    if (!src || dst_cap <= 0) return false;
    int n = WideCharToMultiByte(CP_UTF8, 0, src, -1, dst, dst_cap, NULL, NULL);
    return n > 0;
}
#endif

static FILE *fopen_utf8(const char *path, const char *mode) {
#ifdef _WIN32
    wchar_t wpath[MAX_PATH_BYTES];
    wchar_t wmode[16];
    if (!win32_to_wide(path, wpath, MAX_PATH_BYTES)) return NULL;
    if (!win32_to_wide(mode, wmode, 16)) return NULL;
    return _wfopen(wpath, wmode);
#else
    return fopen(path, mode);
#endif
}

static bool get_cwd_utf8(char *out, size_t cap) {
#ifdef _WIN32
    wchar_t wbuf[MAX_PATH_BYTES];
    DWORD len = GetCurrentDirectoryW(MAX_PATH_BYTES, wbuf);
    if (len == 0 || len >= MAX_PATH_BYTES) return false;
    return win32_to_utf8(wbuf, out, (int)cap);
#else
    return getcwd(out, cap) != NULL;
#endif
}

static bool resolve_dir_utf8(const char *base, const char *rel, char *out, size_t cap) {
    char combined[MAX_PATH_BYTES * 2];
    if (!rel || rel[0] == '\0') {
        snprintf(combined, sizeof(combined), "%s", base);
    } else {
#ifdef _WIN32
        snprintf(combined, sizeof(combined), "%s\\%s", base, rel);
#else
        snprintf(combined, sizeof(combined), "%s/%s", base, rel);
#endif
    }

#ifdef _WIN32
    wchar_t wcomb[MAX_PATH_BYTES * 2];
    wchar_t wfull[MAX_PATH_BYTES];
    if (!win32_to_wide(combined, wcomb, MAX_PATH_BYTES * 2)) return false;
    DWORD n = GetFullPathNameW(wcomb, MAX_PATH_BYTES, wfull, NULL);
    if (n == 0 || n >= MAX_PATH_BYTES) return false;
    DWORD attr = GetFileAttributesW(wfull);
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
    if (!win32_to_utf8(wfull, out, (int)cap)) return false;
    size_t slen = strlen(out);
    while (slen > 3 && (out[slen - 1] == '\\' || out[slen - 1] == '/')) {
        out[--slen] = '\0';
    }
    return true;
#else
    char resolved[PATH_MAX];
    if (!realpath(combined, resolved)) return false;
    struct stat st;
    if (stat(resolved, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    snprintf(out, cap, "%s", resolved);
    return true;
#endif
}

static entry_kind_t classify_program_ext(const char *filename, bool *supported) {
    const char *ext = strrchr(filename, '.');
    *supported = false;
    if (!ext) return ENTRY_TAP;
    if (str_icmp(ext, ".tap") == 0) { *supported = true; return ENTRY_TAP; }
    if (str_icmp(ext, ".sna") == 0) { *supported = true; return ENTRY_SNA; }
    if (str_icmp(ext, ".z80") == 0) { *supported = true; return ENTRY_Z80; }
    return ENTRY_TAP;
}

static int compare_menu_entries(const void *pa, const void *pb) {
    const menu_entry_t *a = (const menu_entry_t *)pa;
    const menu_entry_t *b = (const menu_entry_t *)pb;
    if (a->kind == ENTRY_DIR && b->kind != ENTRY_DIR) return -1;
    if (a->kind != ENTRY_DIR && b->kind == ENTRY_DIR) return 1;
    if (a->kind == ENTRY_DIR && b->kind == ENTRY_DIR) {
        if (strcmp(a->name, "..") == 0) return -1;
        if (strcmp(b->name, "..") == 0) return 1;
    }
    return str_icmp(a->name, b->name);
}

static void menu_scan_directory(program_menu_t *menu, const char *dir_path) {
    char canonical[MAX_PATH_BYTES];
    if (resolve_dir_utf8(dir_path, NULL, canonical, sizeof(canonical))) {
        snprintf(menu->current_dir, sizeof(menu->current_dir), "%s", canonical);
    } else {
        snprintf(menu->current_dir, sizeof(menu->current_dir), "%s", dir_path);
    }

    menu->count = 0;
    menu->program_count = 0;
    menu->selected = 0;
    menu->scroll = 0;
    menu->status_msg[0] = '\0';

    /* Parent directory entry [..] if not already at filesystem root */
    char parent_dir[MAX_PATH_BYTES];
    if (resolve_dir_utf8(menu->current_dir, "..", parent_dir, sizeof(parent_dir)) &&
        str_icmp(parent_dir, menu->current_dir) != 0) {
        menu_entry_t *e = &menu->items[menu->count++];
        snprintf(e->name, sizeof(e->name), "..");
        snprintf(e->full_path, sizeof(e->full_path), "%s", parent_dir);
        e->kind = ENTRY_DIR;
    }

#ifdef _WIN32
    char pattern[MAX_PATH_BYTES + 8];
    snprintf(pattern, sizeof(pattern), "%s\\*", menu->current_dir);
    wchar_t wpattern[MAX_PATH_BYTES + 8];
    if (win32_to_wide(pattern, wpattern, MAX_PATH_BYTES + 8)) {
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW(wpattern, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) continue;
                if (menu->count >= MAX_MENU_ITEMS) break;

                char fname[256];
                if (!win32_to_utf8(fd.cFileName, fname, sizeof(fname))) continue;
                if (fname[0] == '.') continue;

                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                    menu_entry_t *e = &menu->items[menu->count++];
                    snprintf(e->name, sizeof(e->name), "%s", fname);
                    snprintf(e->full_path, sizeof(e->full_path), "%s\\%s", menu->current_dir, fname);
                    e->kind = ENTRY_DIR;
                } else {
                    bool ok = false;
                    entry_kind_t kind = classify_program_ext(fname, &ok);
                    if (ok) {
                        menu_entry_t *e = &menu->items[menu->count++];
                        snprintf(e->name, sizeof(e->name), "%s", fname);
                        snprintf(e->full_path, sizeof(e->full_path), "%s\\%s", menu->current_dir, fname);
                        e->kind = kind;
                        menu->program_count++;
                    }
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
#else
    DIR *d = opendir(menu->current_dir);
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && menu->count < MAX_MENU_ITEMS) {
            if (ent->d_name[0] == '.') continue;
            char full[MAX_PATH_BYTES];
            snprintf(full, sizeof(full), "%s/%s", menu->current_dir, ent->d_name);
            struct stat st;
            if (stat(full, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) {
                menu_entry_t *e = &menu->items[menu->count++];
                snprintf(e->name, sizeof(e->name), "%s", ent->d_name);
                snprintf(e->full_path, sizeof(e->full_path), "%s", full);
                e->kind = ENTRY_DIR;
            } else if (S_ISREG(st.st_mode)) {
                bool ok = false;
                entry_kind_t kind = classify_program_ext(ent->d_name, &ok);
                if (ok) {
                    menu_entry_t *e = &menu->items[menu->count++];
                    snprintf(e->name, sizeof(e->name), "%s", ent->d_name);
                    snprintf(e->full_path, sizeof(e->full_path), "%s", full);
                    e->kind = kind;
                    menu->program_count++;
                }
            }
        }
        closedir(d);
    }
#endif

    if (menu->count > 1) {
        qsort(menu->items, (size_t)menu->count, sizeof(menu_entry_t), compare_menu_entries);
    }

    /* Pre-select the first playable program in the folder if one exists */
    for (int i = 0; i < menu->count; i++) {
        if (menu->items[i].kind != ENTRY_DIR) {
            menu->selected = i;
            if (menu->selected >= MENU_VISIBLE_ROWS) {
                menu->scroll = menu->selected - MENU_VISIBLE_ROWS + 1;
            }
            break;
        }
    }
}

/* --- Memory Bus --- */

static uint8_t zx_mem_read(void *ud, uint16_t addr) {
    zx_t *zx = (zx_t *)ud;
    uint16_t offset = addr & 0x3FFF;

    switch (addr >> 14) {
        case 0: return zx->rom[zx->rom_bank][offset];
        case 1: return zx->ram[5][offset];
        case 2: return zx->ram[2][offset];
        case 3: return zx->ram[zx->ram_bank][offset];
    }
    return 0xFF;
}

static void zx_mem_write(void *ud, uint16_t addr, uint8_t val) {
    zx_t *zx = (zx_t *)ud;
    uint16_t offset = addr & 0x3FFF;

    switch (addr >> 14) {
        case 0: return;
        case 1: zx->ram[5][offset] = val; break;
        case 2: zx->ram[2][offset] = val; break;
        case 3: zx->ram[zx->ram_bank][offset] = val; break;
    }
}

/* --- I/O Bus --- */

static uint8_t zx_io_read(void *ud, uint16_t port) {
    zx_t *zx = (zx_t *)ud;

    if (zx->model == MODEL_128K && (port & 0xC002) == 0xC000) {
        return zx->ay.regs[zx->ay.selected_reg & 0x0F];
    }

    if ((port & 0x0001) == 0) {
        uint8_t high_byte = (uint8_t)(port >> 8);
        uint8_t result = 0xBF;
        for (int row = 0; row < 8; row++) {
            if ((high_byte & (1 << row)) == 0) {
                result &= zx->key_rows[row];
            }
        }
        return result;
    }

    if ((port & 0x00FF) == 0x001F) {
        return 0x00; /* Kempston Joystick */
    }

    return 0xFF;
}

static void zx_io_write(void *ud, uint16_t port, uint8_t val) {
    zx_t *zx = (zx_t *)ud;

    if (zx->model == MODEL_128K) {
        if ((port & 0x8002) == 0x0000 && !zx->paging_locked) {
            zx->ram_bank      = val & 0x07;
            zx->shadow_screen = (val & 0x08) != 0;
            zx->rom_bank      = (val & 0x10) ? 1 : 0;
            zx->paging_locked = (val & 0x20) != 0;
        }
        if ((port & 0xC002) == 0xC000) {
            zx->ay.selected_reg = val & 0x0F;
        }
        if ((port & 0xC002) == 0x8000) {
            ay_write_reg(&zx->ay, zx->ay.selected_reg, val);
        }
    }

    if ((port & 0x0001) == 0) {
        zx->border_color  = val & 0x07;
        zx->speaker_level = (val & 0x10) ? 1 : 0;
    }
}

/* --- Keyboard Matrix (Modifier-Safe with Extended Shift Support) --- */

static void zx_clear_keys(zx_t *zx) {
    memset(&zx->kbd, 0, sizeof(zx->kbd));
    memset(zx->key_rows, 0xFF, sizeof(zx->key_rows));
}

static void zx_rebuild_key_rows(zx_t *zx) {
    for (int r = 0; r < 8; r++) {
        uint8_t row_val = 0xFF;
        for (int b = 0; b < 5; b++) {
            if (zx->kbd.key_matrix[r][b]) {
                row_val &= (uint8_t)~(1 << b);
            }
        }
        zx->key_rows[r] = row_val;
    }

    bool shift_held = zx->kbd.lshift || zx->kbd.rshift;
    bool ctrl_held  = zx->kbd.lctrl  || zx->kbd.rctrl;

    /* CAPS SHIFT: Left/Right Shift, Extended Shift (Tab), or Cursor/Backspace shortcuts */
    if (shift_held || zx->kbd.tab_ext || zx->kbd.backspace ||
        zx->kbd.left || zx->kbd.down || zx->kbd.up || zx->kbd.right) {
        zx->key_rows[0] &= ~1;
    }

    /* SYMBOL SHIFT: Left/Right Ctrl, Extended Shift (Tab), or 128K punctuation shortcuts */
    if (ctrl_held || zx->kbd.tab_ext) {
        zx->key_rows[7] &= ~(1 << 1);
    }

    /* Convenience 128K+ keys */
    if (zx->kbd.backspace) zx->key_rows[4] &= ~1;          /* CAPS + 0 (DELETE) */
    if (zx->kbd.left)      zx->key_rows[3] &= ~(1 << 4);   /* CAPS + 5 */
    if (zx->kbd.down)      zx->key_rows[4] &= ~(1 << 4);   /* CAPS + 6 */
    if (zx->kbd.up)        zx->key_rows[4] &= ~(1 << 3);   /* CAPS + 7 */
    if (zx->kbd.right)     zx->key_rows[4] &= ~(1 << 2);   /* CAPS + 8 */

    if (!shift_held) {
        if (zx->kbd.comma) {
            zx->key_rows[7] &= ~(1 << 1);
            zx->key_rows[7] &= ~(1 << 3); /* SYMBOL + N */
        }
        if (zx->kbd.period) {
            zx->key_rows[7] &= ~(1 << 1);
            zx->key_rows[7] &= ~(1 << 2); /* SYMBOL + M */
        }
        if (zx->kbd.semicolon) {
            zx->key_rows[7] &= ~(1 << 1);
            zx->key_rows[5] &= ~(1 << 1); /* SYMBOL + O */
        }
    }
}

static void zx_update_key(zx_t *zx, SDL_Keycode key, bool pressed) {
    switch (key) {
        case SDLK_LSHIFT:    zx->kbd.lshift    = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_RSHIFT:    zx->kbd.rshift    = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_LCTRL:     zx->kbd.lctrl     = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_RCTRL:     zx->kbd.rctrl     = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_TAB:       zx->kbd.tab_ext   = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_BACKSPACE: zx->kbd.backspace = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_LEFT:      zx->kbd.left      = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_DOWN:      zx->kbd.down      = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_UP:        zx->kbd.up        = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_RIGHT:     zx->kbd.right     = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_COMMA:     zx->kbd.comma     = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_PERIOD:    zx->kbd.period    = pressed; zx_rebuild_key_rows(zx); return;
        case SDLK_SEMICOLON: zx->kbd.semicolon = pressed; zx_rebuild_key_rows(zx); return;
        default: break;
    }

    int row = -1, bit = -1;
    switch (key) {
        case SDLK_z: row = 0; bit = 1; break;
        case SDLK_x: row = 0; bit = 2; break;
        case SDLK_c: row = 0; bit = 3; break;
        case SDLK_v: row = 0; bit = 4; break;

        case SDLK_a: row = 1; bit = 0; break;
        case SDLK_s: row = 1; bit = 1; break;
        case SDLK_d: row = 1; bit = 2; break;
        case SDLK_f: row = 1; bit = 3; break;
        case SDLK_g: row = 1; bit = 4; break;

        case SDLK_q: row = 2; bit = 0; break;
        case SDLK_w: row = 2; bit = 1; break;
        case SDLK_e: row = 2; bit = 2; break;
        case SDLK_r: row = 2; bit = 3; break;
        case SDLK_t: row = 2; bit = 4; break;

        case SDLK_1: row = 3; bit = 0; break;
        case SDLK_2: row = 3; bit = 1; break;
        case SDLK_3: row = 3; bit = 2; break;
        case SDLK_4: row = 3; bit = 3; break;
        case SDLK_5: row = 3; bit = 4; break;

        case SDLK_0: row = 4; bit = 0; break;
        case SDLK_9: row = 4; bit = 1; break;
        case SDLK_8: row = 4; bit = 2; break;
        case SDLK_7: row = 4; bit = 3; break;
        case SDLK_6: row = 4; bit = 4; break;

        case SDLK_p: row = 5; bit = 0; break;
        case SDLK_o: row = 5; bit = 1; break;
        case SDLK_i: row = 5; bit = 2; break;
        case SDLK_u: row = 5; bit = 3; break;
        case SDLK_y: row = 5; bit = 4; break;

        case SDLK_RETURN: case SDLK_KP_ENTER: row = 6; bit = 0; break;
        case SDLK_l: row = 6; bit = 1; break;
        case SDLK_k: row = 6; bit = 2; break;
        case SDLK_j: row = 6; bit = 3; break;
        case SDLK_h: row = 6; bit = 4; break;

        case SDLK_SPACE: row = 7; bit = 0; break;
        case SDLK_m:     row = 7; bit = 2; break;
        case SDLK_n:     row = 7; bit = 3; break;
        case SDLK_b:     row = 7; bit = 4; break;
        default: return;
    }

    zx->kbd.key_matrix[row][bit] = pressed;
    zx_rebuild_key_rows(zx);
}

/* --- ROM Trap at 0x0556 / 0x0562 (LD-BYTES) --- */

static void zx_trap_tape_load(zx_t *zx, bool after_ex_af) {
    z80_t *c = &zx->cpu;
    uint8_t expected_flag = after_ex_af ? c->a_ : c->a;
    bool is_load = ((after_ex_af ? c->f_ : c->f) & Z80_FLAG_C) != 0;

    #define ROM_RET() do { \
        uint16_t lo = zx_mem_read(zx, c->sp); \
        uint16_t hi = zx_mem_read(zx, c->sp + 1); \
        c->sp += 2; \
        c->pc = (uint16_t)((hi << 8) | lo); \
    } while (0)

    while (zx->tap_pos + 2 <= zx->tap_size) {
        uint16_t block_len = (uint16_t)(zx->tap_data[zx->tap_pos] |
                                       (zx->tap_data[zx->tap_pos + 1] << 8));
        zx->tap_pos += 2;

        if (block_len < 2 || zx->tap_pos + block_len > zx->tap_size) {
            zx->tap_pos = zx->tap_size;
            c->f &= ~Z80_FLAG_C;
            ROM_RET();
            return;
        }

        uint8_t flag = zx->tap_data[zx->tap_pos];
        uint8_t *payload = &zx->tap_data[zx->tap_pos + 1];
        uint16_t payload_len = (uint16_t)(block_len - 2);
        zx->tap_pos += block_len;

        if (flag != expected_flag) continue;

        uint8_t checksum = flag;
        uint16_t bytes_to_copy = (c->de < payload_len) ? c->de : payload_len;

        bool force_basic_autostart = (is_load && zx->tap_blocks_loaded == 0 &&
                                      flag == 0x00 && payload_len == 17 &&
                                      payload[0] == 0x00 && (payload[14] & 0x80) != 0);

        for (uint16_t i = 0; i < bytes_to_copy; i++) {
            uint8_t byte = payload[i];
            checksum ^= byte;
            if (is_load) {
                uint8_t mem_byte = (force_basic_autostart && (i == 13 || i == 14)) ? 0x00 : byte;
                zx_mem_write(zx, c->ix, mem_byte);
            } else if (zx_mem_read(zx, c->ix) != byte) {
                c->f &= ~Z80_FLAG_C;
                ROM_RET();
                return;
            }
            c->ix++;
            c->de--;
        }

        if (c->de == 0 && checksum == payload[payload_len]) c->f |= Z80_FLAG_C;
        else c->f &= ~Z80_FLAG_C;

        zx->border_color = 5;
        zx->tap_blocks_loaded++;
        zx->tap_trap_fired = true;
        ROM_RET();
        return;
    }

    c->f &= ~Z80_FLAG_C;
    ROM_RET();
    #undef ROM_RET
}

/* --- Machine Setup & File Loaders (.TAP, .SNA, .Z80) --- */

static void zx_apply_model_roms(zx_t *zx, zx_model_t target_model) {
    if (target_model == MODEL_128K && zx->has_rom128) {
        zx->model = MODEL_128K;
        memcpy(zx->rom[0], zx->rom128[0], 16384);
        memcpy(zx->rom[1], zx->rom128[1], 16384);
        zx->tstates_per_frame = 70908;
    } else if (zx->has_rom48) {
        zx->model = MODEL_48K;
        memcpy(zx->rom[0], zx->rom48, 16384);
        zx->tstates_per_frame = 69888;
    } else if (zx->has_rom128) {
        zx->model = MODEL_128K;
        memcpy(zx->rom[0], zx->rom128[0], 16384);
        memcpy(zx->rom[1], zx->rom128[1], 16384);
        zx->tstates_per_frame = 70908;
    }
}

static void zx_reset_machine(zx_t *zx) {
    z80_reset(&zx->cpu);
    ay_init(&zx->ay);
    memset(zx->ram, 0, sizeof(zx->ram));
    zx_clear_keys(zx);
    zx->border_color = 7;
    zx->speaker_level = 0;
    zx->ram_bank = 0;
    zx->shadow_screen = false;
    zx->rom_bank = 0;
    zx->paging_locked = (zx->model == MODEL_48K);
}

static void zx_step_silent_frames(zx_t *zx, int count) {
    for (int f = 0; f < count; f++) {
        z80_set_int(&zx->cpu, true, 0xFF);
        uint32_t frame_cycles = 0;
        while (frame_cycles < zx->tstates_per_frame) {
            bool basic_rom_active = (zx->model == MODEL_48K) || (zx->rom_bank == 1);
            if (basic_rom_active && zx->tap_data != NULL && zx->tap_pos < zx->tap_size) {
                if (zx->cpu.pc == 0x0556) {
                    zx_trap_tape_load(zx, false);
                } else if (zx->cpu.pc == 0x0562) {
                    zx_trap_tape_load(zx, true);
                }
            }
            uint32_t step = z80_step(&zx->cpu);
            frame_cycles += step;
            if (zx->model == MODEL_128K) {
                (void)ay_step(&zx->ay, step);
            }
            if (frame_cycles >= 32 && zx->cpu.int_line) {
                z80_set_int(&zx->cpu, false, 0xFF);
            }
        }
    }
}

static bool zx_load_tap(zx_t *zx, const char *path) {
    FILE *f = fopen_utf8(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz <= 0) { fclose(f); return false; }

    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return false; }
    size_t nread = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (nread == 0) { free(buf); return false; }

    free(zx->tap_data);
    zx->tap_data = buf;
    zx->tap_size = nread;
    zx->tap_pos = 0;
    zx->tap_blocks_loaded = 0;
    return true;
}

static bool zx_run_tap_immediately(zx_t *zx, const char *path) {
    if (!zx_load_tap(zx, path)) return false;

    zx_reset_machine(zx);
    zx->tap_pos = 0;
    zx->tap_blocks_loaded = 0;

    if (zx->model == MODEL_128K) {
        /* Boot to 128K Startup Menu and select "Tape Loader" (first item) */
        zx_step_silent_frames(zx, 85);
        zx->key_rows[6] &= ~1; /* Press ENTER */
        zx_step_silent_frames(zx, 4);
        zx->key_rows[6] |= 1;  /* Release ENTER */
    } else {
        /* Boot to 48K BASIC prompt and enter LOAD "" */
        zx_step_silent_frames(zx, 120);
        zx->key_rows[6] &= ~(1 << 3); zx_step_silent_frames(zx, 4);
        zx->key_rows[6] |=  (1 << 3); zx_step_silent_frames(zx, 4);
        zx->key_rows[7] &= ~(1 << 1); zx_step_silent_frames(zx, 2);
        zx->key_rows[5] &= ~1;        zx_step_silent_frames(zx, 4);
        zx->key_rows[5] |=  1;        zx_step_silent_frames(zx, 4);
        zx->key_rows[5] &= ~1;        zx_step_silent_frames(zx, 4);
        zx->key_rows[5] |=  1;
        zx->key_rows[7] |=  (1 << 1); zx_step_silent_frames(zx, 4);
        zx->key_rows[6] &= ~1;        zx_step_silent_frames(zx, 4);
        zx->key_rows[6] |=  1;
    }

    /* Fast-forward through ROM tape trap calls until initial program starts executing */
    int idle_frames = 0;
    for (int f = 0; f < 650; f++) {
        zx->tap_trap_fired = false;
        zx_step_silent_frames(zx, 1);

        if (zx->tap_trap_fired) {
            idle_frames = 0;
        } else {
            idle_frames++;
        }

        if (zx->tap_blocks_loaded > 0) {
            if (zx->tap_pos >= zx->tap_size) {
                zx_step_silent_frames(zx, 8);
                break;
            }
            if (idle_frames >= 60) {
                break;
            }
        } else if (idle_frames >= 120) {
            break;
        }
    }

    zx_clear_keys(zx);
    return true;
}

static bool zx_load_sna(zx_t *zx, const char *path) {
    FILE *f = fopen_utf8(path, "rb");
    if (!f) return false;

    fseek(f, 0, SEEK_END);
    long size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 49179) { fclose(f); return false; }

    if (size >= 131103 && zx->model == MODEL_48K && zx->has_rom128) {
        zx_apply_model_roms(zx, MODEL_128K);
    }

    zx_reset_machine(zx);
    free(zx->tap_data);
    zx->tap_data = NULL;
    zx->tap_size = 0;
    zx->tap_pos = 0;

    uint8_t header[27];
    if (fread(header, 1, 27, f) != 27) { fclose(f); return false; }

    if (fread(zx->ram[5], 1, 16384, f) != 16384 ||
        fread(zx->ram[2], 1, 16384, f) != 16384 ||
        fread(zx->ram[0], 1, 16384, f) != 16384) {
        fclose(f);
        return false;
    }

    zx->cpu.i   = header[0];
    zx->cpu.hl_ = (uint16_t)(header[1] | (header[2] << 8));
    zx->cpu.de_ = (uint16_t)(header[3] | (header[4] << 8));
    zx->cpu.bc_ = (uint16_t)(header[5] | (header[6] << 8));
    zx->cpu.af_ = (uint16_t)(header[7] | (header[8] << 8));
    zx->cpu.hl  = (uint16_t)(header[9] | (header[10] << 8));
    zx->cpu.de  = (uint16_t)(header[11] | (header[12] << 8));
    zx->cpu.bc  = (uint16_t)(header[13] | (header[14] << 8));
    zx->cpu.iy  = (uint16_t)(header[15] | (header[16] << 8));
    zx->cpu.ix  = (uint16_t)(header[17] | (header[18] << 8));
    zx->cpu.iff1 = zx->cpu.iff2 = (header[19] & 0x04) != 0;
    zx->cpu.r   = header[20];
    zx->cpu.af  = (uint16_t)(header[21] | (header[22] << 8));
    zx->cpu.sp  = (uint16_t)(header[23] | (header[24] << 8));
    zx->cpu.im  = header[25] & 0x03;
    zx->border_color = header[26] & 0x07;

    if (size >= 131103 && zx->model == MODEL_128K) {
        uint8_t ext[4];
        if (fread(ext, 1, 4, f) != 4) { fclose(f); return false; }
        zx->cpu.pc = (uint16_t)(ext[0] | (ext[1] << 8));
        uint8_t port_7ffd = ext[2];

        uint8_t active_bank = port_7ffd & 0x07;
        if (active_bank != 0) {
            memcpy(zx->ram[active_bank], zx->ram[0], 16384);
        }

        for (int b = 0; b < 8; b++) {
            if (b == 2 || b == 5 || b == active_bank) continue;
            (void)fread(zx->ram[b], 1, 16384, f);
        }

        zx->paging_locked = false;
        zx_io_write(zx, 0x7FFD, port_7ffd);
    } else {
        zx->paging_locked = false;
        if (zx->model == MODEL_128K) {
            zx_io_write(zx, 0x7FFD, 0x30);
        } else {
            zx->paging_locked = true;
        }
        zx->cpu.pc = (uint16_t)(zx_mem_read(zx, zx->cpu.sp) |
                               (zx_mem_read(zx, (uint16_t)(zx->cpu.sp + 1)) << 8));
        zx->cpu.sp += 2;
    }

    fclose(f);
    return true;
}

static size_t z80_decompress_block(const uint8_t *src, size_t src_len,
                                   uint8_t *dst, size_t dst_cap, bool stop_at_end_marker) {
    size_t si = 0, di = 0;
    while (si < src_len && di < dst_cap) {
        if (stop_at_end_marker && si + 4 <= src_len &&
            src[si] == 0x00 && src[si + 1] == 0xED &&
            src[si + 2] == 0xED && src[si + 3] == 0x00) {
            break;
        }
        if (si + 4 <= src_len && src[si] == 0xED && src[si + 1] == 0xED) {
            uint8_t count = src[si + 2];
            uint8_t val   = src[si + 3];
            si += 4;
            for (uint8_t k = 0; k < count && di < dst_cap; k++) {
                dst[di++] = val;
            }
        } else {
            dst[di++] = src[si++];
        }
    }
    return di;
}

static bool zx_load_z80(zx_t *zx, const char *path) {
    FILE *f = fopen_utf8(path, "rb");
    if (!f) return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 30) { fclose(f); return false; }

    uint8_t *buf = (uint8_t *)malloc((size_t)sz);
    if (!buf) { fclose(f); return false; }
    size_t len = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (len < 30) { free(buf); return false; }

    uint16_t pc = (uint16_t)(buf[6] | (buf[7] << 8));
    bool is_v23 = (pc == 0);
    bool is_128k_snap = false;

    if (is_v23) {
        if (len < 55) { free(buf); return false; }
        uint16_t ext_len = (uint16_t)(buf[30] | (buf[31] << 8));
        if (32u + ext_len > len) { free(buf); return false; }
        uint8_t hw = buf[34];
        if (ext_len == 23) {
            is_128k_snap = (hw >= 3);
        } else {
            is_128k_snap = (hw >= 4);
        }
        if (buf[37] & 0x80) is_128k_snap = false;
    }

    if (is_128k_snap && zx->has_rom128) {
        zx_apply_model_roms(zx, MODEL_128K);
    }

    zx_reset_machine(zx);
    free(zx->tap_data);
    zx->tap_data = NULL;
    zx->tap_size = 0;
    zx->tap_pos = 0;

    uint8_t fl1 = buf[12];
    if (fl1 == 255) fl1 = 1;

    zx->cpu.a    = buf[0];
    zx->cpu.f    = buf[1];
    zx->cpu.bc   = (uint16_t)(buf[2] | (buf[3] << 8));
    zx->cpu.hl   = (uint16_t)(buf[4] | (buf[5] << 8));
    zx->cpu.sp   = (uint16_t)(buf[8] | (buf[9] << 8));
    zx->cpu.i    = buf[10];
    zx->cpu.r    = (uint8_t)((buf[11] & 0x7F) | ((fl1 & 0x01) << 7));
    zx->border_color = (fl1 >> 1) & 0x07;
    zx->cpu.de   = (uint16_t)(buf[13] | (buf[14] << 8));
    zx->cpu.bc_  = (uint16_t)(buf[15] | (buf[16] << 8));
    zx->cpu.de_  = (uint16_t)(buf[17] | (buf[18] << 8));
    zx->cpu.hl_  = (uint16_t)(buf[19] | (buf[20] << 8));
    zx->cpu.a_   = buf[21];
    zx->cpu.f_   = buf[22];
    zx->cpu.iy   = (uint16_t)(buf[23] | (buf[24] << 8));
    zx->cpu.ix   = (uint16_t)(buf[25] | (buf[26] << 8));
    zx->cpu.iff1 = buf[27] != 0;
    zx->cpu.iff2 = buf[28] != 0;
    zx->cpu.im   = buf[29] & 0x03;

    if (!is_v23) {
        zx->cpu.pc = pc;
        zx->paging_locked = false;
        if (zx->model == MODEL_128K) zx_io_write(zx, 0x7FFD, 0x30);
        else zx->paging_locked = true;

        uint8_t raw48[49152];
        memset(raw48, 0, sizeof(raw48));
        if (fl1 & 0x20) {
            z80_decompress_block(buf + 30, len - 30, raw48, sizeof(raw48), true);
        } else {
            size_t copy_n = (len - 30 < sizeof(raw48)) ? (len - 30) : sizeof(raw48);
            memcpy(raw48, buf + 30, copy_n);
        }
        memcpy(zx->ram[5], raw48,         16384);
        memcpy(zx->ram[2], raw48 + 16384, 16384);
        memcpy(zx->ram[0], raw48 + 32768, 16384);
    } else {
        uint16_t ext_len = (uint16_t)(buf[30] | (buf[31] << 8));
        zx->cpu.pc = (uint16_t)(buf[32] | (buf[33] << 8));

        zx->paging_locked = false;
        if (is_128k_snap && zx->model == MODEL_128K) {
            zx_io_write(zx, 0x7FFD, buf[35]);
            for (int r = 0; r < 16; r++) {
                ay_write_reg(&zx->ay, (uint8_t)r, buf[39 + r]);
            }
            zx->ay.selected_reg = buf[38] & 0x0F;
        } else if (zx->model == MODEL_128K) {
            zx_io_write(zx, 0x7FFD, 0x30);
        } else {
            zx->paging_locked = true;
        }

        size_t pos = 32u + ext_len;
        while (pos + 3 <= len) {
            uint16_t blen = (uint16_t)(buf[pos] | (buf[pos + 1] << 8));
            uint8_t  page = buf[pos + 2];
            pos += 3;

            int bank = -1;
            if (is_128k_snap) {
                if (page >= 3 && page <= 10) bank = page - 3;
            } else {
                if (page == 8) bank = 5;
                else if (page == 4) bank = 2;
                else if (page == 5) bank = 0;
            }

            if (blen == 0xFFFF) {
                if (pos + 16384 > len) break;
                if (bank >= 0 && bank < 8) memcpy(zx->ram[bank], buf + pos, 16384);
                pos += 16384;
            } else {
                if (pos + blen > len) break;
                if (bank >= 0 && bank < 8) {
                    z80_decompress_block(buf + pos, blen, zx->ram[bank], 16384, false);
                }
                pos += blen;
            }
        }
    }

    free(buf);
    return true;
}

static bool zx_run_program(zx_t *zx, const char *path) {
    bool supported = false;
    entry_kind_t kind = classify_program_ext(path, &supported);
    if (!supported) {
        /* Fallback for extensionless snapshot files */
        return zx_load_sna(zx, path);
    }
    switch (kind) {
        case ENTRY_TAP: return zx_run_tap_immediately(zx, path);
        case ENTRY_SNA: return zx_load_sna(zx, path);
        case ENTRY_Z80: return zx_load_z80(zx, path);
        default:        return false;
    }
}

/* --- ULA Screen & OSD Menu Renderers --- */

static void zx_render_screen(zx_t *zx, uint32_t *pixels) {
    uint32_t border_rgb = zx_palette[zx->border_color];
    bool flash_invert = (zx->frame_counter & 16) != 0;
    const uint8_t *vram = zx->shadow_screen ? zx->ram[7] : zx->ram[5];

    for (int i = 0; i < TOTAL_W * TOTAL_H; i++) pixels[i] = border_rgb;

    for (int y = 0; y < SCREEN_H; y++) {
        uint16_t line_addr = (uint16_t)(((y & 0xC0) << 5) | ((y & 0x07) << 8) | ((y & 0x38) << 2));
        uint16_t attr_row_addr = (uint16_t)(0x1800 + ((y >> 3) * 32));
        uint32_t *dst = &pixels[(y + BORDER_PX) * TOTAL_W + BORDER_PX];

        for (int col = 0; col < 32; col++) {
            uint8_t byte = vram[line_addr + col];
            uint8_t attr = vram[attr_row_addr + col];

            uint8_t ink    = attr & 0x07;
            uint8_t paper  = (attr >> 3) & 0x07;
            uint8_t bright = (attr & 0x40) ? 8 : 0;
            bool flash     = (attr & 0x80) != 0;

            if (flash && flash_invert) {
                uint8_t tmp = ink; ink = paper; paper = tmp;
            }

            uint32_t ink_rgb   = zx_palette[ink + bright];
            uint32_t paper_rgb = zx_palette[paper + bright];

            for (int bit = 7; bit >= 0; bit--) {
                *dst++ = (byte & (1 << bit)) ? ink_rgb : paper_rgb;
            }
        }
    }
}

static const uint8_t *zx_get_rom_font(const zx_t *zx) {
    if (zx->has_rom128) return &zx->rom128[1][0x3D00];
    if (zx->has_rom48)  return &zx->rom48[0x3D00];
    return &zx->rom[0][0x3D00];
}

static void osd_fill_rect(uint32_t *px, int x, int y, int w, int h, uint32_t color) {
    int x0 = (x < 0) ? 0 : x;
    int y0 = (y < 0) ? 0 : y;
    int x1 = (x + w > OSD_W) ? OSD_W : (x + w);
    int y1 = (y + h > OSD_H) ? OSD_H : (y + h);
    for (int ry = y0; ry < y1; ry++) {
        uint32_t *row = &px[ry * OSD_W + x0];
        for (int rx = x0; rx < x1; rx++) {
            *row++ = color;
        }
    }
}

static void osd_draw_border(uint32_t *px, int x, int y, int w, int h, uint32_t color) {
    osd_fill_rect(px, x, y, w, 1, color);
    osd_fill_rect(px, x, y + h - 1, w, 1, color);
    osd_fill_rect(px, x, y, 1, h, color);
    osd_fill_rect(px, x + w - 1, y, 1, h, color);
}

/* Transliterate common UTF-8 Latin accents to clean ASCII for the 8x8 ROM font */
static char utf8_next_ascii(const char **p) {
    unsigned char c = (unsigned char)**p;
    if (c == 0) return 0;
    (*p)++;
    if (c < 0x80) {
        if (c < 0x20 || c > 0x7E || c == '^' || c == '`') return ' ';
        return (char)c;
    }
    if (c == 0xC3 && **p != 0) {
        unsigned char c2 = (unsigned char)*(*p)++;
        switch (c2) {
            case 0x80: case 0x81: case 0x82: case 0x83: case 0x84: return 'A';
            case 0x87: return 'C';
            case 0x88: case 0x89: case 0x8A: case 0x8B: return 'E';
            case 0x8C: case 0x8D: case 0x8E: case 0x8F: return 'I';
            case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: return 'O';
            case 0x99: case 0x9A: case 0x9B: case 0x9C: return 'U';
            case 0xA0: case 0xA1: case 0xA2: case 0xA3: case 0xA4: return 'a';
            case 0xA7: return 'c';
            case 0xA8: case 0xA9: case 0xAA: case 0xAB: return 'e';
            case 0xAC: case 0xAD: case 0xAE: case 0xAF: return 'i';
            case 0xB2: case 0xB3: case 0xB4: case 0xB5: case 0xB6: return 'o';
            case 0xB9: case 0xBA: case 0xBB: case 0xBC: return 'u';
            default: return '?';
        }
    }
    while (((unsigned char)**p & 0xC0) == 0x80) (*p)++;
    return '?';
}

static void osd_draw_char(uint32_t *px, const uint8_t *font, int x, int y,
                          char ch, uint32_t fg, int scale) {
    if (ch < 0x20 || ch > 0x7E) ch = '?';
    const uint8_t *glyph = &font[(ch - 0x20) * 8];
    for (int gy = 0; gy < 8; gy++) {
        uint8_t bits = glyph[gy];
        for (int gx = 0; gx < 8; gx++) {
            if (bits & (0x80 >> gx)) {
                osd_fill_rect(px, x + gx * scale, y + gy * scale, scale, scale, fg);
            }
        }
    }
}

static void osd_draw_text(uint32_t *px, const uint8_t *font, int x, int y,
                          const char *text, uint32_t fg, int scale, int max_chars) {
    const char *p = text;
    int drawn = 0;
    while (*p && (max_chars <= 0 || drawn < max_chars)) {
        char ch = utf8_next_ascii(&p);
        if (!ch) break;
        osd_draw_char(px, font, x + drawn * 8 * scale, y, ch, fg, scale);
        drawn++;
    }
}

/* Crisp 10x9 retro CRT TV glyph (antennas + screen + side dials) for OSD footer */
static void osd_draw_tv_icon(uint32_t *px, int x, int y, uint32_t color) {
    static const uint16_t rows[9] = {
        0x108, /* ..#....#.. */
        0x090, /* ...#..#... */
        0x1FE, /* .########. */
        0x209, /* #......#.# */
        0x20B, /* #......#.#  (dial 1) */
        0x209, /* #......#.# */
        0x20B, /* #......#.#  (dial 2) */
        0x209, /* #......#.# */
        0x1FE  /* .########. */
    };
    for (int ry = 0; ry < 9; ry++) {
        uint16_t bits = rows[ry];
        for (int rx = 0; rx < 10; rx++) {
            if (bits & (0x200u >> rx)) {
                osd_fill_rect(px, x + rx, y + ry, 1, 1, color);
            }
        }
    }
}

static void zx_render_menu_osd(const zx_t *zx, const program_menu_t *menu, uint32_t *px) {
    const uint8_t *font = zx_get_rom_font(zx);

    /* Outer card background & frame */
    osd_fill_rect(px, 0, 0, OSD_W, OSD_H, 0xFF15171C);
    osd_draw_border(px, 0, 0, OSD_W, OSD_H, 0xFF525868);
    osd_draw_border(px, 2, 2, OSD_W - 4, OSD_H - 4, 0xFF2B2F3A);

    /* Header bar */
    osd_fill_rect(px, 4, 4, OSD_W - 8, 42, 0xFF20242E);
    osd_fill_rect(px, 4, 45, OSD_W - 8, 2, 0xFF3E4454);

    /* ZX Spectrum 128K diagonal 4-color rainbow stripe in header */
    static const uint32_t stripe_cols[4] = { 0xFFE42323, 0xFFF2CA00, 0xFF00B844, 0xFF00B2E4 };
    for (int s = 0; s < 4; s++) {
        int bx = OSD_W - 108 + s * 16;
        for (int ry = 4; ry < 45; ry++) {
            int shift = (45 - ry) / 3;
            osd_fill_rect(px, bx + shift, ry, 10, 1, stripe_cols[s]);
        }
    }

    osd_draw_text(px, font, 18, 17, "SELECT PROGRAM TO RUN", 0xFFF4F6FA, 2, 26);

    /* Current directory bar */
    osd_fill_rect(px, 14, 54, OSD_W - 28, 22, 0xFF101216);
    osd_draw_border(px, 14, 54, OSD_W - 28, 22, 0xFF343846);
    osd_draw_text(px, font, 22, 61, "Folder:", 0xFF8CA0C0, 1, 8);

    const char *dir_view = menu->current_dir;
    size_t dlen = strlen(dir_view);
    if (dlen > 64) dir_view += (dlen - 64);
    osd_draw_text(px, font, 84, 61, dir_view, 0xFFD6DCE8, 1, 64);

    /* File list box */
    int list_x = 14, list_y = 84, list_w = OSD_W - 28, list_h = MENU_VISIBLE_ROWS * 17 + 10;
    osd_fill_rect(px, list_x, list_y, list_w, list_h, 0xFF0D0E12);
    osd_draw_border(px, list_x, list_y, list_w, list_h, 0xFF3A4050);

    for (int row = 0; row < MENU_VISIBLE_ROWS; row++) {
        int idx = menu->scroll + row;
        if (idx >= menu->count) break;

        const menu_entry_t *item = &menu->items[idx];
        int ry = list_y + 5 + row * 17;
        bool is_sel = (idx == menu->selected);

        if (is_sel) {
            osd_fill_rect(px, list_x + 3, ry - 2, list_w - 16, 16, 0xFF1E4E79);
            osd_draw_border(px, list_x + 3, ry - 2, list_w - 16, 16, 0xFF4BA3E3);
        }

        const char *tag = "[TAP]";
        uint32_t tag_col = 0xFF4DD0E1;
        uint32_t name_col = is_sel ? 0xFFFFFFFF : 0xFFDCE2EE;

        switch (item->kind) {
            case ENTRY_DIR:
                tag = "[DIR]";
                tag_col = 0xFFFFCA4B;
                name_col = is_sel ? 0xFFFFECA8 : 0xFFE8C872;
                break;
            case ENTRY_TAP:
                tag = "[TAP]";
                tag_col = 0xFF4DD0E1;
                break;
            case ENTRY_SNA:
                tag = "[SNA]";
                tag_col = 0xFF6AE38B;
                break;
            case ENTRY_Z80:
                tag = "[Z80]";
                tag_col = 0xFFFF8A65;
                break;
        }

        if (is_sel) {
            osd_draw_text(px, font, list_x + 10, ry + 2, ">", 0xFFFFFFFF, 1, 1);
        }
        osd_draw_text(px, font, list_x + 24, ry + 2, tag, tag_col, 1, 5);
        osd_draw_text(px, font, list_x + 74, ry + 2, item->name, name_col, 1, 64);
    }

    /* Scrollbar if needed */
    if (menu->count > MENU_VISIBLE_ROWS) {
        int sb_x = list_x + list_w - 9;
        int sb_y = list_y + 4;
        int sb_h = list_h - 8;
        osd_fill_rect(px, sb_x, sb_y, 5, sb_h, 0xFF1D2028);
        int thumb_h = (sb_h * MENU_VISIBLE_ROWS) / menu->count;
        if (thumb_h < 14) thumb_h = 14;
        int max_scroll = menu->count - MENU_VISIBLE_ROWS;
        int thumb_y = sb_y + ((sb_h - thumb_h) * menu->scroll) / max_scroll;
        osd_fill_rect(px, sb_x, thumb_y, 5, thumb_h, 0xFF6E7A94);
    }

    /* Helpful English notice when current folder has no .TAP / .SNA / .Z80 programs yet */
    if (menu->program_count == 0) {
        int msg_y = list_y + list_h - 46;
        osd_fill_rect(px, list_x + 12, msg_y, list_w - 32, 36, 0xFF1A1D26);
        osd_draw_border(px, list_x + 12, msg_y, list_w - 32, 36, 0xFF3E4558);
        osd_draw_text(px, font, list_x + 24, msg_y + 7,
                      "No .TAP, .SNA, or .Z80 programs found in this folder.",
                      0xFFFFCA64, 1, 68);
        osd_draw_text(px, font, list_x + 24, msg_y + 20,
                      "Place program files here or open [DIR] folders above to browse.",
                      0xFFB4BECE, 1, 68);
    }

    /* Status / Item Counter Line */
    int info_y = list_y + list_h + 8;
    if (menu->status_msg[0] != '\0') {
        osd_draw_text(px, font, 16, info_y, menu->status_msg, 0xFFFF6E6E, 1, 76);
    } else {
        char summary[96];
        snprintf(summary, sizeof(summary),
                 "Item %d of %d   (%d playable program%s in folder - runs immediately)",
                 (menu->count > 0) ? (menu->selected + 1) : 0,
                 menu->count,
                 menu->program_count,
                 (menu->program_count == 1) ? "" : "s");
        osd_draw_text(px, font, 16, info_y, summary, 0xFF9AA6BC, 1, 76);
    }

    /* Footer Controls Panel */
    int foot_y = OSD_H - 54;
    osd_fill_rect(px, 14, foot_y, OSD_W - 28, 42, 0xFF1F232D);
    osd_draw_border(px, 14, foot_y, OSD_W - 28, 42, 0xFF3A4152);
    osd_draw_text(px, font, 24, foot_y + 9,
                  "UP/DOWN: Select     ENTER: Run Program / Open Folder     BKSP: Parent",
                  0xFFE6ECF5, 1, 73);
    osd_draw_text(px, font, 24,  foot_y + 24, "PGUP/PGDN: Page",     0xFFB0BACB, 1, 20);
    osd_draw_text(px, font, 160, foot_y + 24, "F8: Keyboard",        0xFFB0BACB, 1, 16);
    osd_draw_tv_icon(px, 272, foot_y + 23, 0xFFE8B454);
    osd_draw_text(px, font, 286, foot_y + 24, "F10: Full Screen/TV", 0xFFF2D08A, 1, 22);
    osd_draw_text(px, font, 472, foot_y + 24, "F5/ESC: Close",       0xFFB0BACB, 1, 16);
}

static void zx_render_keyb_fallback_osd(const zx_t *zx, uint32_t *px) {
    const uint8_t *font = zx_get_rom_font(zx);
    osd_fill_rect(px, 0, 0, OSD_W, OSD_H, 0xFF15171C);
    osd_draw_border(px, 0, 0, OSD_W, OSD_H, 0xFF525868);
    osd_draw_text(px, font, 24, 24, "ZX SPECTRUM 128K KEYBOARD REFERENCE", 0xFFFFFFFF, 2, 35);
    osd_draw_text(px, font, 24, 90,  "CAPS SHIFT     : Left Shift or Right Shift", 0xFFFFCA4B, 1, 70);
    osd_draw_text(px, font, 24, 120, "SYMBOL SHIFT   : Left Ctrl or Right Ctrl", 0xFFFF6E6E, 1, 70);
    osd_draw_text(px, font, 24, 150, "EXTENDED SHIFT : Shift + Ctrl (or Tab)", 0xFF6AE38B, 1, 70);
    osd_draw_tv_icon(px, 24, 194, 0xFFE8B454);
    osd_draw_text(px, font, 40, 195, "F10           : Toggle Full Screen / TV Mode", 0xFFF2D08A, 1, 68);
    osd_draw_text(px, font, 24, 430, "Press F8 or ESC to close", 0xFFB8C0D0, 1, 70);
}

typedef enum {
    CHROME_BTN_NONE  = 0,
    CHROME_BTN_MENU  = 1,
    CHROME_BTN_POWER = 2,
    CHROME_BTN_TV    = 3
} chrome_btn_t;

typedef struct {
    SDL_Rect     menu_rect;
    SDL_Rect     power_rect;
    SDL_Rect     tv_rect;
    bool         floating;
    chrome_btn_t hovered;
    chrome_btn_t pressed;
    SDL_Texture *menu_tex;
    SDL_Texture *power_tex;
    SDL_Texture *tv_tex;
    int          menu_key;
    int          power_key;
    int          tv_key;
    SDL_Texture *tip_tex;
    int          tip_w;
    int          tip_h;
    int          tip_key;
    SDL_Cursor  *cursor_arrow;
    SDL_Cursor  *cursor_hand;
    bool         using_hand;
} zx_chrome_ui_t;

typedef struct {
    SDL_Texture *tex;
    int          scale_x;
    int          scale_y;
    bool         target_supported;
} zx_prescale_t;

static double zx_pixel_aspect(zx_model_t model) {
    return (model == MODEL_128K) ? ZX128_PIXEL_ASPECT : ZX48_PIXEL_ASPECT;
}

static SDL_Rect zx_compute_screen_rect(int output_w, int output_h, double pixel_aspect) {
    SDL_Rect screen = { 0, 0, output_w, output_h };
    if (output_w <= 0 || output_h <= 0) {
        return screen;
    }

    double target_dar = ((double)TOTAL_W / (double)TOTAL_H) * pixel_aspect;
    double host_dar   = (double)output_w / (double)output_h;

    if (host_dar >= target_dar) {
        screen.h = output_h;
        screen.w = (int)((double)output_h * target_dar + 0.5);
        if (screen.w > output_w) screen.w = output_w;
    } else {
        screen.w = output_w;
        screen.h = (int)((double)output_w / target_dar + 0.5);
        if (screen.h > output_h) screen.h = output_h;
    }

    if (screen.w < 1) screen.w = 1;
    if (screen.h < 1) screen.h = 1;
    screen.x = (output_w - screen.w) / 2;
    screen.y = (output_h - screen.h) / 2;
    return screen;
}

typedef struct {
    SDL_Rect tv_dst;
    SDL_Rect screen_dst;
} zx_tv_layout_t;

static zx_tv_layout_t zx_compute_tv_layout(int output_w, int output_h,
                                           int tv_w, int tv_h,
                                           double pixel_aspect) {
    zx_tv_layout_t layout;
    memset(&layout, 0, sizeof(layout));
    if (output_w <= 0 || output_h <= 0 || tv_w <= 0 || tv_h <= 0) {
        return layout;
    }

    /* Uniformly scale the TV image to fit the display without distorting it */
    double sx = (double)output_w / (double)tv_w;
    double sy = (double)output_h / (double)tv_h;
    double scale = (sx < sy) ? sx : sy;

    int dw = (int)((double)tv_w * scale + 0.5);
    int dh = (int)((double)tv_h * scale + 0.5);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    if (dw > output_w) dw = output_w;
    if (dh > output_h) dh = output_h;

    layout.tv_dst.x = (output_w - dw) / 2;
    layout.tv_dst.y = (output_h - dh) / 2;
    layout.tv_dst.w = dw;
    layout.tv_dst.h = dh;

    /* Center the ZX Spectrum display inside the CRT opening while preserving the
     * authentic PAL pixel aspect ratio and covering the curved aperture so the
     * Spectrum border fills seamlessly right up to the rounded bezel. */
    double crt_cx = (double)layout.tv_dst.x + (double)layout.tv_dst.w * TV_CRT_CX_NORM;
    double crt_cy = (double)layout.tv_dst.y + (double)layout.tv_dst.h * TV_CRT_CY_NORM;
    double cov_w  = (double)layout.tv_dst.w * TV_CRT_W_NORM;
    double cov_h  = (double)layout.tv_dst.h * TV_CRT_H_NORM;

    double target_dar = ((double)TOTAL_W / (double)TOTAL_H) * pixel_aspect;
    double sw, sh;
    if (cov_w / cov_h >= target_dar) {
        sw = cov_w;
        sh = cov_w / target_dar;
    } else {
        sh = cov_h;
        sw = cov_h * target_dar;
    }

    int isw = (int)(sw + 0.5);
    int ish = (int)(sh + 0.5);
    if (isw < 1) isw = 1;
    if (ish < 1) ish = 1;

    layout.screen_dst.x = (int)(crt_cx - (double)isw * 0.5 + 0.5);
    layout.screen_dst.y = (int)(crt_cy - (double)ish * 0.5 + 0.5);
    layout.screen_dst.w = isw;
    layout.screen_dst.h = ish;
    return layout;
}

static void zx_compute_adaptive_bezel(int screen_dim, int margin,
                                      int *out_rim, int *out_bezel, int *out_body) {
    if (margin <= 0) {
        *out_rim = 0;
        *out_bezel = 0;
        *out_body = 0;
        return;
    }

    int target_rim   = (int)(screen_dim * 0.012f + 0.5f);
    int target_bezel = (int)(screen_dim * 0.036f + 0.5f);
    int target_body  = (int)(screen_dim * 0.060f + 0.5f);
    if (target_rim < 2) target_rim = 2;
    if (target_bezel < 4) target_bezel = 4;
    if (target_body < 6) target_body = 6;

    int target_total = target_rim + target_bezel + target_body;
    if (margin >= target_total) {
        *out_rim   = target_rim;
        *out_bezel = target_bezel;
        *out_body  = target_body;
    } else {
        float ratio = (float)margin / (float)target_total;
        int rim   = (int)(target_rim * ratio + 0.5f);
        int bezel = (int)(target_bezel * ratio + 0.5f);
        int body  = margin - rim - bezel;
        if (body < 0) {
            bezel += body;
            body = 0;
        }
        if (bezel < 0) {
            rim += bezel;
            bezel = 0;
        }
        *out_rim   = rim;
        *out_bezel = bezel;
        *out_body  = body;
    }
}

static SDL_Rect zx_compute_osd_rect(int output_w, int output_h) {
    float max_w = output_w * 0.90f;
    float max_h = output_h * 0.90f;
    int int_sx = (int)(max_w / (float)OSD_W);
    int int_sy = (int)(max_h / (float)OSD_H);
    int int_s  = (int_sx < int_sy) ? int_sx : int_sy;

    int dw, dh;
    if (int_s >= 1 && (float)(OSD_H * int_s) >= max_h * 0.65f) {
        dw = OSD_W * int_s;
        dh = OSD_H * int_s;
    } else {
        float sx = max_w / (float)OSD_W;
        float sy = max_h / (float)OSD_H;
        float s  = (sx < sy) ? sx : sy;
        dw = (int)(OSD_W * s + 0.5f);
        dh = (int)(OSD_H * s + 0.5f);
    }

    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    SDL_Rect rect = { (output_w - dw) / 2, (output_h - dh) / 2, dw, dh };
    return rect;
}

static void zx_ensure_prescale_texture(SDL_Renderer *ren, zx_prescale_t *prescale,
                                       int screen_w, int screen_h) {
    if (!prescale->target_supported) return;

    int want_sx = screen_w / TOTAL_W;
    int want_sy = screen_h / TOTAL_H;
    if (want_sx < 1) want_sx = 1;
    if (want_sy < 1) want_sy = 1;
    if (want_sx > MAX_PRESCALE_FACTOR) want_sx = MAX_PRESCALE_FACTOR;
    if (want_sy > MAX_PRESCALE_FACTOR) want_sy = MAX_PRESCALE_FACTOR;

    if (prescale->tex && prescale->scale_x == want_sx && prescale->scale_y == want_sy) {
        return;
    }

    if (prescale->tex) {
        SDL_DestroyTexture(prescale->tex);
        prescale->tex = NULL;
    }
    prescale->scale_x = 0;
    prescale->scale_y = 0;

    /* Linear filtering on the integer-oversampled target gives sharp-bilinear output */
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    while (want_sx >= 1 && want_sy >= 1) {
        SDL_Texture *t = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
            SDL_TEXTUREACCESS_TARGET, TOTAL_W * want_sx, TOTAL_H * want_sy);
        if (t) {
            prescale->tex = t;
            prescale->scale_x = want_sx;
            prescale->scale_y = want_sy;
            break;
        }
        if (want_sx == 1 && want_sy == 1) break;
        want_sx = (want_sx > 1) ? (want_sx / 2) : 1;
        want_sy = (want_sy > 1) ? (want_sy / 2) : 1;
    }
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
}

/* --- Discrete CRT Cabinet Hardware Controls ("?" Menu & Power On/Off) --- */

static float ui_sqrtf(float x) {
    if (x <= 0.0f) return 0.0f;
    float g = (x >= 1.0f) ? x * 0.5f : 1.0f;
    for (int i = 0; i < 6; i++) {
        g = 0.5f * (g + x / g);
    }
    return g;
}

static float ui_fabsf(float x) {
    return (x < 0.0f) ? -x : x;
}

static float ui_clampf(float x, float lo, float hi) {
    if (x < lo) return lo;
    if (x > hi) return hi;
    return x;
}

static float ui_sd_segment(float px, float py, float ax, float ay, float bx, float by) {
    float pax = px - ax, pay = py - ay;
    float bax = bx - ax, bay = by - ay;
    float denom = bax * bax + bay * bay;
    float h = (denom > 1e-6f) ? ui_clampf((pax * bax + pay * bay) / denom, 0.0f, 1.0f) : 0.0f;
    float dx = pax - bax * h;
    float dy = pay - bay * h;
    return ui_sqrtf(dx * dx + dy * dy);
}

/* Signed distance for IEC 5009 Power On/Off symbol (open ring + top vertical stem) */
static float ui_sd_power_icon(float nx, float ny) {
    const float ring_r = 0.365f;
    const float ring_cy = 0.045f;
    const float half_w = 0.068f;
    const float sin_gap = 0.615661f; /* sin(38 deg) */
    const float cos_gap = 0.788011f; /* cos(38 deg) */

    float ax = ui_fabsf(nx);
    float ay = ny - ring_cy;
    float d_arc;
    if (ay < 0.0f && ax * cos_gap < (-ay) * sin_gap) {
        float ex = ring_r * sin_gap;
        float ey = -ring_r * cos_gap;
        float dx = ax - ex;
        float dy = ay - ey;
        d_arc = ui_sqrtf(dx * dx + dy * dy) - half_w;
    } else {
        d_arc = ui_fabsf(ui_sqrtf(ax * ax + ay * ay) - ring_r) - half_w;
    }

    float d_stem = ui_sd_segment(nx, ny, 0.0f, -0.435f, 0.0f, -0.025f) - half_w;
    return (d_arc < d_stem) ? d_arc : d_stem;
}

/* Signed distance for geometric "?" indicator matching the power symbol stroke weight */
static float ui_sd_question_icon(float nx, float ny) {
    const float rq = 0.210f;
    const float cy = -0.200f;
    const float half_w = 0.068f;
    const float sin40 = 0.642788f;
    const float cos40 = 0.766044f;

    float ax = nx;
    float ay = ny - cy;
    float end_x = rq * cos40;
    float end_y = cy + rq * sin40;

    float d_arc;
    if (ay <= 0.0f || (ax > 0.0f && ay * cos40 <= ax * sin40)) {
        d_arc = ui_fabsf(ui_sqrtf(ax * ax + ay * ay) - rq) - half_w;
    } else {
        float d1x = nx - (-rq), d1y = ny - cy;
        float d2x = nx - end_x, d2y = ny - end_y;
        float d1 = ui_sqrtf(d1x * d1x + d1y * d1y);
        float d2 = ui_sqrtf(d2x * d2x + d2y * d2y);
        d_arc = ((d1 < d2) ? d1 : d2) - half_w;
    }

    float d_neck = ui_sd_segment(nx, ny, end_x, end_y, 0.0f, 0.065f) - half_w;
    float d_stem = ui_sd_segment(nx, ny, 0.0f, 0.065f, 0.0f, 0.165f) - half_w;
    float d_dot  = ui_sqrtf(nx * nx + (ny - 0.390f) * (ny - 0.390f)) - 0.078f;

    float d = d_arc;
    if (d_neck < d) d = d_neck;
    if (d_stem < d) d = d_stem;
    if (d_dot  < d) d = d_dot;
    return d;
}

static float ui_sd_round_box(float px, float py, float cx, float cy,
                             float bx, float by, float r) {
    float qx = ui_fabsf(px - cx) - (bx - r);
    float qy = ui_fabsf(py - cy) - (by - r);
    float ox = (qx > 0.0f) ? qx : 0.0f;
    float oy = (qy > 0.0f) ? qy : 0.0f;
    float inside = (qx > qy) ? qx : qy;
    if (inside > 0.0f) inside = 0.0f;
    return ui_sqrtf(ox * ox + oy * oy) + inside - r;
}

/* Signed distance for vintage CRT TV icon (screen + side dials + rabbit-ear antennas) */
static float ui_sd_tv_icon(float nx, float ny) {
    const float hw = 0.056f;
    float d_box  = ui_fabsf(ui_sd_round_box(nx, ny, 0.0f, 0.12f, 0.43f, 0.28f, 0.085f)) - hw;
    float d_div  = ui_sd_segment(nx, ny, 0.19f, -0.14f, 0.19f, 0.38f) - (hw * 0.82f);
    float d_dot1 = ui_sqrtf((nx - 0.305f) * (nx - 0.305f) + (ny - 0.02f) * (ny - 0.02f)) - 0.048f;
    float d_dot2 = ui_sqrtf((nx - 0.305f) * (nx - 0.305f) + (ny - 0.18f) * (ny - 0.18f)) - 0.048f;
    float d_ant1 = ui_sd_segment(nx, ny, -0.02f, -0.17f, -0.22f, -0.42f) - (hw * 0.85f);
    float d_ant2 = ui_sd_segment(nx, ny,  0.02f, -0.17f,  0.22f, -0.42f) - (hw * 0.85f);

    float d = d_box;
    if (d_div  < d) d = d_div;
    if (d_dot1 < d) d = d_dot1;
    if (d_dot2 < d) d = d_dot2;
    if (d_ant1 < d) d = d_ant1;
    if (d_ant2 < d) d = d_ant2;
    return d;
}

/*
 * State values:
 *   0 = rest, 1 = hovered, 2 = pressed, 3 = active (menu/TV on), 4 = active + hovered
 */
static SDL_Texture *zx_build_chrome_button_tex(SDL_Renderer *ren, int size,
                                               chrome_btn_t kind, int state, bool floating) {
    if (size < 16) size = 16;
    if (size > 96) size = 96;

    uint32_t buf[96 * 96];

    /* Palette harmonized with the vintage matte CRT TV frame */
    float face_top_r, face_top_g, face_top_b, face_a;
    float face_bot_r, face_bot_g, face_bot_b;
    float rim_r, rim_g, rim_b, rim_a;
    float icon_r, icon_g, icon_b, icon_a;

    if (kind == CHROME_BTN_POWER) {
        if (state == 2) {
            face_top_r = 40;  face_top_g = 24;  face_top_b = 24;  face_a = floating ? 0.92f : 1.0f;
            face_bot_r = 30;  face_bot_g = 18;  face_bot_b = 18;
            rim_r      = 232; rim_g      = 90;  rim_b      = 82;  rim_a  = 0.95f;
            icon_r     = 255; icon_g     = 118; icon_b     = 110; icon_a = 1.0f;
        } else if (state == 1) {
            face_top_r = 62;  face_top_g = 38;  face_top_b = 37;  face_a = floating ? 0.92f : 1.0f;
            face_bot_r = 46;  face_bot_g = 28;  face_bot_b = 27;
            rim_r      = 235; rim_g      = 94;  rim_b      = 86;  rim_a  = 0.90f;
            icon_r     = 255; icon_g     = 116; icon_b     = 108; icon_a = 1.0f;
        } else {
            face_top_r = floating ? 26.0f : 41.0f;
            face_top_g = floating ? 26.0f : 40.0f;
            face_top_b = floating ? 28.0f : 37.0f;
            face_bot_r = floating ? 18.0f : 33.0f;
            face_bot_g = floating ? 18.0f : 32.0f;
            face_bot_b = floating ? 20.0f : 29.0f;
            face_a     = floating ? 0.82f : 1.0f;
            rim_r      = floating ? 190.0f : 68.0f;
            rim_g      = floating ? 186.0f : 66.0f;
            rim_b      = floating ? 178.0f : 60.0f;
            rim_a      = floating ? 0.36f : 1.0f;
            icon_r     = floating ? 216.0f : 168.0f;
            icon_g     = floating ? 202.0f : 152.0f;
            icon_b     = floating ? 194.0f : 144.0f;
            icon_a     = floating ? 0.94f : 0.92f;
        }
    } else if (kind == CHROME_BTN_TV) {
        if (state == 2) {
            face_top_r = 62;  face_top_g = 43;  face_top_b = 18;  face_a = floating ? 0.94f : 1.0f;
            face_bot_r = 46;  face_bot_g = 32;  face_bot_b = 14;
            rim_r      = 244; rim_g      = 186; rim_b      = 88;  rim_a  = 0.96f;
            icon_r     = 255; icon_g     = 248; icon_b     = 232; icon_a = 1.0f;
        } else if (state == 4) {
            face_top_r = 104; face_top_g = 70;  face_top_b = 28;  face_a = floating ? 0.96f : 1.0f;
            face_bot_r = 76;  face_bot_g = 52;  face_bot_b = 20;
            rim_r      = 250; rim_g      = 196; rim_b      = 98;  rim_a  = 1.0f;
            icon_r     = 255; icon_g     = 250; icon_b     = 236; icon_a = 1.0f;
        } else if (state == 3) {
            face_top_r = 86;  face_top_g = 58;  face_top_b = 24;  face_a = floating ? 0.92f : 1.0f;
            face_bot_r = 62;  face_bot_g = 42;  face_bot_b = 16;
            rim_r      = 236; rim_g      = 174; rim_b      = 72;  rim_a  = 0.94f;
            icon_r     = 255; icon_g     = 244; icon_b     = 222; icon_a = 1.0f;
        } else if (state == 1) {
            face_top_r = 62;  face_top_g = 53;  face_top_b = 39;  face_a = floating ? 0.92f : 1.0f;
            face_bot_r = 46;  face_bot_g = 39;  face_bot_b = 29;
            rim_r      = 236; rim_g      = 178; rim_b      = 86;  rim_a  = 0.90f;
            icon_r     = 255; icon_g     = 244; icon_b     = 224; icon_a = 1.0f;
        } else {
            face_top_r = floating ? 26.0f : 41.0f;
            face_top_g = floating ? 26.0f : 40.0f;
            face_top_b = floating ? 28.0f : 37.0f;
            face_bot_r = floating ? 18.0f : 33.0f;
            face_bot_g = floating ? 18.0f : 32.0f;
            face_bot_b = floating ? 20.0f : 29.0f;
            face_a     = floating ? 0.82f : 1.0f;
            rim_r      = floating ? 190.0f : 68.0f;
            rim_g      = floating ? 186.0f : 66.0f;
            rim_b      = floating ? 178.0f : 60.0f;
            rim_a      = floating ? 0.36f : 1.0f;
            icon_r     = floating ? 218.0f : 168.0f;
            icon_g     = floating ? 208.0f : 158.0f;
            icon_b     = floating ? 192.0f : 142.0f;
            icon_a     = floating ? 0.94f : 0.92f;
        }
    } else {
        if (state == 2) {
            face_top_r = 26;  face_top_g = 46;  face_top_b = 68;  face_a = floating ? 0.94f : 1.0f;
            face_bot_r = 20;  face_bot_g = 36;  face_bot_b = 54;
            rim_r      = 96;  rim_g      = 184; rim_b      = 236; rim_a  = 0.95f;
            icon_r     = 255; icon_g     = 255; icon_b     = 255; icon_a = 1.0f;
        } else if (state == 4) {
            face_top_r = 38;  face_top_g = 82;  face_top_b = 122; face_a = floating ? 0.95f : 1.0f;
            face_bot_r = 28;  face_bot_g = 62;  face_bot_b = 94;
            rim_r      = 112; rim_g      = 198; rim_b      = 248; rim_a  = 1.0f;
            icon_r     = 255; icon_g     = 255; icon_b     = 255; icon_a = 1.0f;
        } else if (state == 3) {
            face_top_r = 30;  face_top_g = 68;  face_top_b = 104; face_a = floating ? 0.92f : 1.0f;
            face_bot_r = 22;  face_bot_g = 50;  face_bot_b = 78;
            rim_r      = 88;  rim_g      = 176; rim_b      = 230; rim_a  = 0.92f;
            icon_r     = 244; icon_g     = 248; icon_b     = 255; icon_a = 1.0f;
        } else if (state == 1) {
            face_top_r = 54;  face_top_g = 58;  face_top_b = 64;  face_a = floating ? 0.92f : 1.0f;
            face_bot_r = 40;  face_bot_g = 43;  face_bot_b = 48;
            rim_r      = 98;  rim_g      = 182; rim_b      = 232; rim_a  = 0.88f;
            icon_r     = 244; icon_g     = 247; icon_b     = 252; icon_a = 1.0f;
        } else {
            face_top_r = floating ? 26.0f : 41.0f;
            face_top_g = floating ? 26.0f : 40.0f;
            face_top_b = floating ? 28.0f : 37.0f;
            face_bot_r = floating ? 18.0f : 33.0f;
            face_bot_g = floating ? 18.0f : 32.0f;
            face_bot_b = floating ? 20.0f : 29.0f;
            face_a     = floating ? 0.82f : 1.0f;
            rim_r      = floating ? 190.0f : 68.0f;
            rim_g      = floating ? 186.0f : 66.0f;
            rim_b      = floating ? 178.0f : 60.0f;
            rim_a      = floating ? 0.36f : 1.0f;
            icon_r     = floating ? 212.0f : 160.0f;
            icon_g     = floating ? 208.0f : 156.0f;
            icon_b     = floating ? 200.0f : 146.0f;
            icon_a     = floating ? 0.94f : 0.92f;
        }
    }

    float press_dy = (state == 2) ? 0.045f : 0.0f;
    const float inv_size = 2.0f / (float)size;
    const float r_body = 0.855f;
    const float r_rim_inner = 0.785f;
    const float r_cavity = 0.965f;

    for (int py = 0; py < size; py++) {
        for (int px = 0; px < size; px++) {
            float acc_r = 0.0f, acc_g = 0.0f, acc_b = 0.0f, acc_a = 0.0f;

            /* 4x4 supersampling with premultiplied alpha accumulation for zero-halo AA */
            for (int sy = 0; sy < 4; sy++) {
                float ny = ((float)py + ((float)sy + 0.5f) * 0.25f) * inv_size - 1.0f;
                for (int sx = 0; sx < 4; sx++) {
                    float nx = ((float)px + ((float)sx + 0.5f) * 0.25f) * inv_size - 1.0f;
                    float dist = ui_sqrtf(nx * nx + ny * ny);

                    float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;

                    if (dist <= r_body) {
                        float grad = ui_clampf(0.5f - 0.5f * (ny / r_body), 0.0f, 1.0f);
                        sr = face_bot_r + (face_top_r - face_bot_r) * grad;
                        sg = face_bot_g + (face_top_g - face_bot_g) * grad;
                        sb = face_bot_b + (face_top_b - face_bot_b) * grad;
                        sa = face_a;

                        if (dist > r_rim_inner) {
                            /* Blend hairline tactile rim over face */
                            float out_a = rim_a + sa * (1.0f - rim_a);
                            if (out_a > 1e-5f) {
                                sr = (rim_r * rim_a + sr * sa * (1.0f - rim_a)) / out_a;
                                sg = (rim_g * rim_a + sg * sa * (1.0f - rim_a)) / out_a;
                                sb = (rim_b * rim_a + sb * sa * (1.0f - rim_a)) / out_a;
                                sa = out_a;
                            }
                        } else {
                            float d_icon;
                            if (kind == CHROME_BTN_POWER) {
                                d_icon = ui_sd_power_icon(nx, ny - press_dy);
                            } else if (kind == CHROME_BTN_TV) {
                                d_icon = ui_sd_tv_icon(nx, ny - press_dy);
                            } else {
                                d_icon = ui_sd_question_icon(nx, ny - press_dy);
                            }
                            if (d_icon <= 0.0f) {
                                float out_a = icon_a + sa * (1.0f - icon_a);
                                if (out_a > 1e-5f) {
                                    sr = (icon_r * icon_a + sr * sa * (1.0f - icon_a)) / out_a;
                                    sg = (icon_g * icon_a + sg * sa * (1.0f - icon_a)) / out_a;
                                    sb = (icon_b * icon_a + sb * sa * (1.0f - icon_a)) / out_a;
                                    sa = out_a;
                                }
                            }
                        }
                    } else if (dist <= r_cavity) {
                        if (floating) {
                            /* Soft drop-shadow lift when floating over Spectrum border */
                            float t = 1.0f - (dist - r_body) / (r_cavity - r_body);
                            sr = 6.0f; sg = 6.0f; sb = 8.0f;
                            sa = 0.42f * t * t;
                        } else {
                            /* Subtle molded CRT cabinet cavity recess: top shadow, bottom catchlight */
                            if (ny < 0.0f) {
                                float w = ui_clampf(-ny / dist, 0.0f, 1.0f);
                                sr = 10.0f; sg = 10.0f; sb = 9.0f;
                                sa = 0.50f * w;
                            } else {
                                float w = ui_clampf(ny / dist, 0.0f, 1.0f);
                                sr = 230.0f; sg = 224.0f; sb = 210.0f;
                                sa = 0.09f * w;
                            }
                        }
                    }

                    acc_r += sr * sa;
                    acc_g += sg * sa;
                    acc_b += sb * sa;
                    acc_a += sa;
                }
            }

            float final_a = acc_a * 0.0625f;
            uint32_t a8 = (uint32_t)(ui_clampf(final_a * 255.0f + 0.5f, 0.0f, 255.0f));
            uint32_t r8 = 0, g8 = 0, b8 = 0;
            if (acc_a > 1e-5f) {
                r8 = (uint32_t)(ui_clampf((acc_r / acc_a) + 0.5f, 0.0f, 255.0f));
                g8 = (uint32_t)(ui_clampf((acc_g / acc_a) + 0.5f, 0.0f, 255.0f));
                b8 = (uint32_t)(ui_clampf((acc_b / acc_a) + 0.5f, 0.0f, 255.0f));
            }
            buf[py * size + px] = (a8 << 24) | (r8 << 16) | (g8 << 8) | b8;
        }
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
        SDL_TEXTUREACCESS_STREAMING, size, size);
    if (!tex) return NULL;
    SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
    SDL_UpdateTexture(tex, NULL, buf, size * (int)sizeof(uint32_t));
    return tex;
}

static SDL_Texture *zx_build_tooltip_tex(SDL_Renderer *ren, const uint8_t *font,
                                         const char *label, uint32_t border_argb,
                                         int scale, int *out_w, int *out_h) {
    int len = (int)strlen(label);
    int pad_x = 8 * scale;
    int pad_y = 5 * scale;
    int w = len * 8 * scale + pad_x * 2;
    int h = 8 * scale + pad_y * 2;
    if (w > 512) w = 512;
    if (h > 64)  h = 64;

    uint32_t *buf = (uint32_t *)calloc((size_t)(w * h), sizeof(uint32_t));
    if (!buf) return NULL;

    const uint32_t bg = 0xEA16181E;
    const uint32_t fg = 0xFFF2F5FA;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            bool corner = ((x == 0 || x == w - 1) && (y == 0 || y == h - 1));
            if (corner) continue;
            bool is_edge = (x == 0 || x == w - 1 || y == 0 || y == h - 1 ||
                            ((x == 1 || x == w - 2) && (y == 1 || y == h - 2)));
            buf[y * w + x] = is_edge ? border_argb : bg;
        }
    }

    for (int i = 0; i < len; i++) {
        char ch = label[i];
        if (ch < 0x20 || ch > 0x7E) ch = '?';
        const uint8_t *glyph = &font[(ch - 0x20) * 8];
        int gx0 = pad_x + i * 8 * scale;
        int gy0 = pad_y;
        for (int gy = 0; gy < 8; gy++) {
            uint8_t bits = glyph[gy];
            for (int gx = 0; gx < 8; gx++) {
                if (bits & (0x80 >> gx)) {
                    for (int sy = 0; sy < scale; sy++) {
                        int py = gy0 + gy * scale + sy;
                        if (py < 0 || py >= h) continue;
                        for (int sx = 0; sx < scale; sx++) {
                            int px = gx0 + gx * scale + sx;
                            if (px >= 0 && px < w) buf[py * w + px] = fg;
                        }
                    }
                }
            }
        }
    }

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
        SDL_TEXTUREACCESS_STREAMING, w, h);
    if (tex) {
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        SDL_UpdateTexture(tex, NULL, buf, w * (int)sizeof(uint32_t));
        *out_w = w;
        *out_h = h;
    }
    free(buf);
    return tex;
}

static void zx_compute_chrome_layout(int output_w, int output_h, zx_model_t model,
                                     bool tv_mode, int tv_w, int tv_h,
                                     zx_chrome_ui_t *chrome) {
    bool has_tv = (tv_w > 0 && tv_h > 0);
    memset(&chrome->tv_rect, 0, sizeof(chrome->tv_rect));

    if (tv_mode && has_tv) {
        zx_tv_layout_t tv = zx_compute_tv_layout(output_w, output_h, tv_w, tv_h,
                                                 zx_pixel_aspect(model));
        int right_margin = output_w - (tv.tv_dst.x + tv.tv_dst.w);
        int btn_size = (int)(output_h * 0.036f + 0.5f);
        if (btn_size < 30) btn_size = 30;
        if (btn_size > 52) btn_size = 52;

        chrome->floating = true;
        if (right_margin >= 56) {
            /* Dock vertically in the dark margin outside the Grundig TV cabinet */
            if (btn_size > right_margin - 12) btn_size = right_margin - 12;
            int cx      = tv.tv_dst.x + tv.tv_dst.w + right_margin / 2;
            int top_pad = (int)(btn_size * 0.55f + 0.5f);
            int gap     = (int)(btn_size * 0.34f + 0.5f);

            chrome->power_rect.x = cx - btn_size / 2;
            chrome->power_rect.y = tv.tv_dst.y + top_pad;
            chrome->power_rect.w = btn_size;
            chrome->power_rect.h = btn_size;

            chrome->menu_rect.x  = cx - btn_size / 2;
            chrome->menu_rect.y  = chrome->power_rect.y + btn_size + gap;
            chrome->menu_rect.w  = btn_size;
            chrome->menu_rect.h  = btn_size;

            chrome->tv_rect.x    = cx - btn_size / 2;
            chrome->tv_rect.y    = chrome->menu_rect.y + btn_size + gap;
            chrome->tv_rect.w    = btn_size;
            chrome->tv_rect.h    = btn_size;
        } else {
            /* Compact top-right floating cluster on narrow displays */
            int pad = 12;
            int gap = 10;

            chrome->power_rect.x = output_w - pad - btn_size;
            chrome->power_rect.y = pad;
            chrome->power_rect.w = btn_size;
            chrome->power_rect.h = btn_size;

            chrome->menu_rect.x  = chrome->power_rect.x - gap - btn_size;
            chrome->menu_rect.y  = pad;
            chrome->menu_rect.w  = btn_size;
            chrome->menu_rect.h  = btn_size;

            chrome->tv_rect.x    = chrome->menu_rect.x - gap - btn_size;
            chrome->tv_rect.y    = pad;
            chrome->tv_rect.w    = btn_size;
            chrome->tv_rect.h    = btn_size;
        }
        return;
    }

    SDL_Rect screen = zx_compute_screen_rect(output_w, output_h, zx_pixel_aspect(model));
    int margin_l = screen.x;
    int margin_r = output_w - (screen.x + screen.w);
    int margin_x = (margin_l < margin_r) ? margin_l : margin_r;

    int rim_x, bezel_x, body_x;
    zx_compute_adaptive_bezel(screen.w, margin_x, &rim_x, &bezel_x, &body_x);

    if (body_x >= 44) {
        /* Docked vertically inside the right-hand matte CRT television cabinet */
        int btn_size = (int)(output_h * 0.039f + 0.5f);
        if (btn_size < 32) btn_size = 32;
        if (btn_size > 64) btn_size = 64;
        if (btn_size > body_x - 12) btn_size = body_x - 12;

        int panel_x0 = screen.x + screen.w + rim_x + bezel_x;
        int cx       = panel_x0 + body_x / 2;
        int top_pad  = (int)(btn_size * 0.55f + 0.5f);
        int gap      = (int)(btn_size * 0.34f + 0.5f);

        chrome->floating     = false;
        chrome->power_rect.x = cx - btn_size / 2;
        chrome->power_rect.y = screen.y + top_pad;
        chrome->power_rect.w = btn_size;
        chrome->power_rect.h = btn_size;

        chrome->menu_rect.x  = cx - btn_size / 2;
        chrome->menu_rect.y  = chrome->power_rect.y + btn_size + gap;
        chrome->menu_rect.w  = btn_size;
        chrome->menu_rect.h  = btn_size;

        if (has_tv) {
            chrome->tv_rect.x = cx - btn_size / 2;
            chrome->tv_rect.y = chrome->menu_rect.y + btn_size + gap;
            chrome->tv_rect.w = btn_size;
            chrome->tv_rect.h = btn_size;
        }
    } else {
        /* Responsive top-right floating cluster for narrow / 4:3 / 5:4 / portrait displays */
        int btn_size = (int)(output_h * 0.036f + 0.5f);
        if (btn_size < 30) btn_size = 30;
        if (btn_size > 52) btn_size = 52;
        int pad = 12;
        int gap = 10;

        chrome->floating     = true;
        chrome->power_rect.x = output_w - pad - btn_size;
        chrome->power_rect.y = pad;
        chrome->power_rect.w = btn_size;
        chrome->power_rect.h = btn_size;

        chrome->menu_rect.x  = chrome->power_rect.x - gap - btn_size;
        chrome->menu_rect.y  = pad;
        chrome->menu_rect.w  = btn_size;
        chrome->menu_rect.h  = btn_size;

        if (has_tv) {
            chrome->tv_rect.x = chrome->menu_rect.x - gap - btn_size;
            chrome->tv_rect.y = pad;
            chrome->tv_rect.w = btn_size;
            chrome->tv_rect.h = btn_size;
        }
    }
}

static bool zx_point_in_circle_rect(int px, int py, SDL_Rect r) {
    if (r.w <= 0 || r.h <= 0) return false;
    float cx = (float)r.x + (float)r.w * 0.5f;
    float cy = (float)r.y + (float)r.h * 0.5f;
    float rad = (float)r.w * 0.5f;
    float dx = (float)px - cx;
    float dy = (float)py - cy;
    return (dx * dx + dy * dy) <= (rad * rad);
}

static chrome_btn_t zx_hit_test_chrome(const zx_chrome_ui_t *chrome, int px, int py) {
    if (zx_point_in_circle_rect(px, py, chrome->power_rect)) return CHROME_BTN_POWER;
    if (zx_point_in_circle_rect(px, py, chrome->menu_rect))  return CHROME_BTN_MENU;
    if (zx_point_in_circle_rect(px, py, chrome->tv_rect))    return CHROME_BTN_TV;
    return CHROME_BTN_NONE;
}

static void zx_chrome_update_cursor(zx_chrome_ui_t *chrome) {
    bool want_hand = (chrome->hovered != CHROME_BTN_NONE);
    if (want_hand == chrome->using_hand) return;
    if (want_hand && chrome->cursor_hand) {
        SDL_SetCursor(chrome->cursor_hand);
        chrome->using_hand = true;
    } else if (!want_hand && chrome->cursor_arrow) {
        SDL_SetCursor(chrome->cursor_arrow);
        chrome->using_hand = false;
    }
}

static void zx_chrome_destroy(zx_chrome_ui_t *chrome) {
    if (chrome->tv_tex)    { SDL_DestroyTexture(chrome->tv_tex);    chrome->tv_tex = NULL; }
    if (chrome->menu_tex)  { SDL_DestroyTexture(chrome->menu_tex);  chrome->menu_tex = NULL; }
    if (chrome->power_tex) { SDL_DestroyTexture(chrome->power_tex); chrome->power_tex = NULL; }
    if (chrome->tip_tex)   { SDL_DestroyTexture(chrome->tip_tex);   chrome->tip_tex = NULL; }
    if (chrome->cursor_hand)  { SDL_FreeCursor(chrome->cursor_hand);  chrome->cursor_hand = NULL; }
    if (chrome->cursor_arrow) { SDL_FreeCursor(chrome->cursor_arrow); chrome->cursor_arrow = NULL; }
}

static void zx_render_chrome_controls(SDL_Renderer *ren, const zx_t *zx,
                                      zx_chrome_ui_t *chrome, ui_mode_t ui_mode,
                                      bool tv_mode, int tv_w, int tv_h,
                                      int output_w, int output_h) {
    zx_compute_chrome_layout(output_w, output_h, zx->model, tv_mode, tv_w, tv_h, chrome);

    int power_state = 0;
    if (chrome->pressed == CHROME_BTN_POWER && chrome->hovered == CHROME_BTN_POWER) {
        power_state = 2;
    } else if (chrome->hovered == CHROME_BTN_POWER) {
        power_state = 1;
    }

    int menu_state = 0;
    if (chrome->pressed == CHROME_BTN_MENU && chrome->hovered == CHROME_BTN_MENU) {
        menu_state = 2;
    } else if (ui_mode == UI_MENU_F5) {
        menu_state = (chrome->hovered == CHROME_BTN_MENU) ? 4 : 3;
    } else if (chrome->hovered == CHROME_BTN_MENU) {
        menu_state = 1;
    }

    int tv_state = 0;
    if (chrome->pressed == CHROME_BTN_TV && chrome->hovered == CHROME_BTN_TV) {
        tv_state = 2;
    } else if (tv_mode) {
        tv_state = (chrome->hovered == CHROME_BTN_TV) ? 4 : 3;
    } else if (chrome->hovered == CHROME_BTN_TV) {
        tv_state = 1;
    }

    int pkey = (chrome->power_rect.w << 4) | (power_state << 1) | (chrome->floating ? 1 : 0);
    if (!chrome->power_tex || chrome->power_key != pkey) {
        if (chrome->power_tex) SDL_DestroyTexture(chrome->power_tex);
        chrome->power_tex = zx_build_chrome_button_tex(
            ren, chrome->power_rect.w, CHROME_BTN_POWER, power_state, chrome->floating);
        chrome->power_key = pkey;
    }

    int mkey = (chrome->menu_rect.w << 4) | (menu_state << 1) | (chrome->floating ? 1 : 0);
    if (!chrome->menu_tex || chrome->menu_key != mkey) {
        if (chrome->menu_tex) SDL_DestroyTexture(chrome->menu_tex);
        chrome->menu_tex = zx_build_chrome_button_tex(
            ren, chrome->menu_rect.w, CHROME_BTN_MENU, menu_state, chrome->floating);
        chrome->menu_key = mkey;
    }

    if (chrome->tv_rect.w > 0) {
        int tvkey = (chrome->tv_rect.w << 4) | (tv_state << 1) | (chrome->floating ? 1 : 0);
        if (!chrome->tv_tex || chrome->tv_key != tvkey) {
            if (chrome->tv_tex) SDL_DestroyTexture(chrome->tv_tex);
            chrome->tv_tex = zx_build_chrome_button_tex(
                ren, chrome->tv_rect.w, CHROME_BTN_TV, tv_state, chrome->floating);
            chrome->tv_key = tvkey;
        }
    }

    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    if (chrome->power_tex) SDL_RenderCopy(ren, chrome->power_tex, NULL, &chrome->power_rect);
    if (chrome->menu_tex)  SDL_RenderCopy(ren, chrome->menu_tex,  NULL, &chrome->menu_rect);
    if (chrome->tv_rect.w > 0 && chrome->tv_tex) {
        SDL_RenderCopy(ren, chrome->tv_tex, NULL, &chrome->tv_rect);
    }

    /* Subtle hover tooltip with Sinclair ROM typography */
    if (chrome->hovered != CHROME_BTN_NONE) {
        int tip_scale = (output_h >= 1400) ? 2 : 1;
        int tkey = ((int)chrome->hovered << 8)
                 | ((ui_mode == UI_MENU_F5 ? 1 : 0) << 5)
                 | ((tv_mode ? 1 : 0) << 4)
                 | tip_scale;
        if (!chrome->tip_tex || chrome->tip_key != tkey) {
            if (chrome->tip_tex) SDL_DestroyTexture(chrome->tip_tex);
            const char *label;
            uint32_t border_col;
            if (chrome->hovered == CHROME_BTN_POWER) {
                label = "POWER OFF (F12)";
                border_col = 0xE8B84A44;
            } else if (chrome->hovered == CHROME_BTN_TV) {
                label = tv_mode ? "FULL SCREEN (F10)" : "TV MODE (F10)";
                border_col = 0xE8E0A048;
            } else if (ui_mode == UI_MENU_F5) {
                label = "CLOSE MENU (F5)";
                border_col = 0xE84BA3E3;
            } else {
                label = "PROGRAMS (F5)";
                border_col = 0xE84BA3E3;
            }
            chrome->tip_tex = zx_build_tooltip_tex(
                ren, zx_get_rom_font(zx), label, border_col, tip_scale,
                &chrome->tip_w, &chrome->tip_h);
            chrome->tip_key = tkey;
        }

        if (chrome->tip_tex && chrome->tip_w > 0 && chrome->tip_h > 0) {
            SDL_Rect anchor;
            if (chrome->hovered == CHROME_BTN_POWER)      anchor = chrome->power_rect;
            else if (chrome->hovered == CHROME_BTN_TV)    anchor = chrome->tv_rect;
            else                                          anchor = chrome->menu_rect;

            int tx = anchor.x - chrome->tip_w - 10;
            int ty = anchor.y + (anchor.h - chrome->tip_h) / 2;
            bool horizontal = (chrome->power_rect.y == chrome->menu_rect.y);
            if (horizontal) {
                /* In horizontal floating layout, show tooltip neatly below the hovered button */
                tx = anchor.x + anchor.w - chrome->tip_w;
                ty = anchor.y + anchor.h + 8;
            }
            if (tx < 8) tx = 8;
            if (tx + chrome->tip_w > output_w - 8) tx = output_w - chrome->tip_w - 8;
            if (ty < 8) ty = 8;
            if (ty + chrome->tip_h > output_h - 8) ty = output_h - chrome->tip_h - 8;

            SDL_Rect tip_dst = { tx, ty, chrome->tip_w, chrome->tip_h };
            SDL_RenderCopy(ren, chrome->tip_tex, NULL, &tip_dst);
        }
    }
}

static void zx_map_window_to_output(SDL_Window *win, int output_w, int output_h,
                                    int raw_x, int raw_y, int *out_x, int *out_y) {
    int win_w = output_w, win_h = output_h;
    SDL_GetWindowSize(win, &win_w, &win_h);
    if (win_w > 0 && win_h > 0 && (win_w != output_w || win_h != output_h)) {
        *out_x = (int)((double)raw_x * (double)output_w / (double)win_w + 0.5);
        *out_y = (int)((double)raw_y * (double)output_h / (double)win_h + 0.5);
    } else {
        *out_x = raw_x;
        *out_y = raw_y;
    }
}

static void zx_render_tv(SDL_Renderer *ren, SDL_Texture *tex,
                         zx_prescale_t *prescale, const zx_t *zx,
                         zx_chrome_ui_t *chrome,
                         SDL_Texture *osd_tex, SDL_Texture *kb_tex,
                         int kb_w, int kb_h,
                         SDL_Texture *tv_tex, int tv_w, int tv_h,
                         bool tv_mode, ui_mode_t ui_mode,
                         int output_w, int output_h) {
    bool use_tv_overlay = (tv_mode && tv_tex != NULL && tv_w > 0 && tv_h > 0);
    zx_tv_layout_t tv_layout;
    SDL_Rect screen;

    if (use_tv_overlay) {
        tv_layout = zx_compute_tv_layout(output_w, output_h, tv_w, tv_h,
                                         zx_pixel_aspect(zx->model));
        screen = tv_layout.screen_dst;
    } else {
        memset(&tv_layout, 0, sizeof(tv_layout));
        screen = zx_compute_screen_rect(output_w, output_h, zx_pixel_aspect(zx->model));
    }

    /* Pass 1: Nearest-neighbor integer oversample + row-locked CRT scanlines */
    bool used_prescale = false;
    zx_ensure_prescale_texture(ren, prescale, screen.w, screen.h);
    if (prescale->tex && SDL_SetRenderTarget(ren, prescale->tex) == 0) {
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
        SDL_RenderCopy(ren, tex, NULL, NULL);

        if (prescale->scale_y >= 2) {
            int scan_h = (prescale->scale_y + 2) / 4;
            if (scan_h < 1) scan_h = 1;
            int pre_w = TOTAL_W * prescale->scale_x;
            SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(ren, 0, 0, 0, 24);
            for (int row = 0; row < TOTAL_H; row++) {
                int y = (row + 1) * prescale->scale_y - scan_h;
                if (scan_h == 1) {
                    SDL_RenderDrawLine(ren, 0, y, pre_w - 1, y);
                } else {
                    SDL_Rect sl = { 0, y, pre_w, scan_h };
                    SDL_RenderFillRect(ren, &sl);
                }
            }
        }

        SDL_SetRenderTarget(ren, NULL);
        used_prescale = true;
    }

    /* Pass 2: Present proportional Spectrum screen inside Grundig TV or normal bezel */
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
    if (use_tv_overlay) {
        SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
        SDL_RenderClear(ren);
    } else {
        int margin_l = screen.x;
        int margin_r = output_w - (screen.x + screen.w);
        int margin_t = screen.y;
        int margin_b = output_h - (screen.y + screen.h);
        int margin_x = (margin_l < margin_r) ? margin_l : margin_r;
        int margin_y = (margin_t < margin_b) ? margin_t : margin_b;

        int rim_x, bezel_x, body_x;
        int rim_y, bezel_y, body_y;
        zx_compute_adaptive_bezel(screen.w, margin_x, &rim_x, &bezel_x, &body_x);
        zx_compute_adaptive_bezel(screen.h, margin_y, &rim_y, &bezel_y, &body_y);

        int total_bezel_x = rim_x + bezel_x;
        int total_bezel_y = rim_y + bezel_y;
        int total_body_x  = total_bezel_x + body_x;
        int total_body_y  = total_bezel_y + body_y;

        SDL_Rect tv_body = {
            screen.x - total_body_x,
            screen.y - total_body_y,
            screen.w + total_body_x * 2,
            screen.h + total_body_y * 2
        };
        SDL_Rect tv_bezel = {
            screen.x - total_bezel_x,
            screen.y - total_bezel_y,
            screen.w + total_bezel_x * 2,
            screen.h + total_bezel_y * 2
        };
        SDL_Rect screen_rim = {
            screen.x - rim_x,
            screen.y - rim_y,
            screen.w + rim_x * 2,
            screen.h + rim_y * 2
        };

        SDL_SetRenderDrawColor(ren, 17, 17, 16, 255);
        SDL_RenderClear(ren);

        if (body_x > 0 || body_y > 0) {
            SDL_SetRenderDrawColor(ren, 47, 46, 43, 255);
            SDL_RenderFillRect(ren, &tv_body);
        }
        if (bezel_x > 0 || bezel_y > 0) {
            SDL_SetRenderDrawColor(ren, 91, 88, 80, 255);
            SDL_RenderFillRect(ren, &tv_bezel);
        }
        if (rim_x > 0 || rim_y > 0) {
            SDL_SetRenderDrawColor(ren, 12, 12, 11, 255);
            SDL_RenderFillRect(ren, &screen_rim);
        }
    }

    if (used_prescale) {
        SDL_RenderCopy(ren, prescale->tex, NULL, &screen);
    } else {
        SDL_RenderCopy(ren, tex, NULL, &screen);
        if (screen.h >= TOTAL_H * 2) {
            SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(ren, 0, 0, 0, 24);
            for (int row = 0; row < TOTAL_H; row++) {
                int y = screen.y + (int)(((row + 1) * (double)screen.h) / (double)TOTAL_H) - 1;
                if (y >= screen.y && y < screen.y + screen.h) {
                    SDL_RenderDrawLine(ren, screen.x, y, screen.x + screen.w - 1, y);
                }
            }
        }
    }

    if (use_tv_overlay) {
        SDL_RenderCopy(ren, tv_tex, NULL, &tv_layout.tv_dst);
    }

    if (ui_mode == UI_MENU_F5) {
        SDL_Rect full = { 0, 0, output_w, output_h };
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(ren, 0, 0, 0, 170);
        SDL_RenderFillRect(ren, &full);

        SDL_Rect menu_dst = zx_compute_osd_rect(output_w, output_h);
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
        SDL_RenderCopy(ren, osd_tex, NULL, &menu_dst);
    } else if (ui_mode == UI_KEYB_F8) {
        SDL_Rect full = { 0, 0, output_w, output_h };
        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
        SDL_SetRenderDrawColor(ren, 0, 0, 0, 215);
        SDL_RenderFillRect(ren, &full);

        SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
        if (kb_tex && kb_w > 0 && kb_h > 0) {
            float max_w = output_w * 0.92f;
            float max_h = output_h * 0.90f;
            float sx = max_w / (float)kb_w;
            float sy = max_h / (float)kb_h;
            float kscale = (sx < sy) ? sx : sy;
            int dw = (int)(kb_w * kscale);
            int dh = (int)(kb_h * kscale);
            SDL_Rect kb_dst = { (output_w - dw) / 2, (output_h - dh) / 2, dw, dh };
            SDL_Rect frame = { kb_dst.x - 3, kb_dst.y - 3, kb_dst.w + 6, kb_dst.h + 6 };
            SDL_SetRenderDrawColor(ren, 74, 78, 90, 255);
            SDL_RenderFillRect(ren, &frame);
            SDL_RenderCopy(ren, kb_tex, NULL, &kb_dst);
        } else {
            SDL_Rect menu_dst = zx_compute_osd_rect(output_w, output_h);
            SDL_RenderCopy(ren, osd_tex, NULL, &menu_dst);
        }
    }

    zx_render_chrome_controls(ren, zx, chrome, ui_mode,
                              use_tv_overlay, tv_w, tv_h, output_w, output_h);

    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
    SDL_RenderPresent(ren);
}

static bool load_rom_file(const char *base_dir, const char *rel_path, uint8_t *dst, size_t size) {
    FILE *f = fopen_utf8(rel_path, "rb");
    if (!f && base_dir && base_dir[0] != '\0') {
        char full[MAX_PATH_BYTES];
        snprintf(full, sizeof(full), "%s%s", base_dir, rel_path);
        f = fopen_utf8(full, "rb");
    }
    if (!f) return false;
    size_t n = fread(dst, 1, size, f);
    fclose(f);
    return n == size;
}

static SDL_Texture *load_keyboard_texture(SDL_Renderer *ren, const char *base_dir,
                                          int *out_w, int *out_h) {
    *out_w = 0;
    *out_h = 0;
    const char *candidates[2] = { "assets/keyboard_128k.bmp", "keyboard_128k.bmp" };
    SDL_Surface *surf = NULL;

    for (int i = 0; i < 2 && !surf; i++) {
        surf = SDL_LoadBMP(candidates[i]);
        if (!surf && base_dir && base_dir[0] != '\0') {
            char full[MAX_PATH_BYTES];
            snprintf(full, sizeof(full), "%s%s", base_dir, candidates[i]);
            surf = SDL_LoadBMP(full);
        }
    }
    if (!surf) return NULL;

    /* Use linear filtering so small keycap labels stay crisp at any display size */
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_Texture *tex = SDL_CreateTextureFromSurface(ren, surf);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    SDL_FreeSurface(surf);

    if (tex) {
        SDL_QueryTexture(tex, NULL, NULL, out_w, out_h);
    }
    return tex;
}

static SDL_Texture *load_tv_texture(SDL_Renderer *ren, const char *base_dir,
                                    int *out_w, int *out_h) {
    *out_w = 0;
    *out_h = 0;
    const char *candidates[2] = { "assets/tv_grundig.bmp", "tv_grundig.bmp" };
    SDL_Surface *surf = NULL;

    for (int i = 0; i < 2 && !surf; i++) {
        surf = SDL_LoadBMP(candidates[i]);
        if (!surf && base_dir && base_dir[0] != '\0') {
            char full[MAX_PATH_BYTES];
            snprintf(full, sizeof(full), "%s%s", base_dir, candidates[i]);
            surf = SDL_LoadBMP(full);
        }
    }
    if (!surf) return NULL;

    /* Linear filtering keeps the wood grain and curved CRT glass aperture smooth */
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "1");
    SDL_Texture *tex = SDL_CreateTextureFromSurface(ren, surf);
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    SDL_FreeSurface(surf);

    if (tex) {
        SDL_SetTextureBlendMode(tex, SDL_BLENDMODE_BLEND);
        SDL_QueryTexture(tex, NULL, NULL, out_w, out_h);
    }
    return tex;
}

static void menu_adjust_scroll(program_menu_t *menu) {
    if (menu->count <= 0) {
        menu->selected = 0;
        menu->scroll = 0;
        return;
    }
    if (menu->selected < 0) menu->selected = 0;
    if (menu->selected >= menu->count) menu->selected = menu->count - 1;
    if (menu->selected < menu->scroll) menu->scroll = menu->selected;
    if (menu->selected >= menu->scroll + MENU_VISIBLE_ROWS) {
        menu->scroll = menu->selected - MENU_VISIBLE_ROWS + 1;
    }
}

static void zx_toggle_f5_menu(zx_t *zx, program_menu_t *menu,
                              SDL_AudioDeviceID audio_dev,
                              ui_mode_t *ui_mode, bool *osd_dirty) {
    zx_clear_keys(zx);
    SDL_ClearQueuedAudio(audio_dev);
    if (*ui_mode == UI_MENU_F5) {
        *ui_mode = UI_NONE;
    } else {
        int prev_sel = menu->selected;
        menu_scan_directory(menu, menu->current_dir);
        if (prev_sel >= 0 && prev_sel < menu->count) {
            menu->selected = prev_sel;
            menu_adjust_scroll(menu);
        }
        *ui_mode = UI_MENU_F5;
        *osd_dirty = true;
    }
}

int main(int argc, char **argv) {
#ifdef _WIN32
    enable_win32_dpi_awareness();
#endif
#ifdef ZX_WIN32_CUSTOM_MAIN
    SDL_SetMainReady();
#endif

    static zx_t zx;
    static program_menu_t menu;
    memset(&zx, 0, sizeof(zx));
    memset(&menu, 0, sizeof(menu));
    zx_clear_keys(&zx);

    zx_model_t requested_model = MODEL_128K;
    const char *media_file = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-48k") == 0) requested_model = MODEL_48K;
        else if (strcmp(argv[i], "-128k") == 0) requested_model = MODEL_128K;
        else media_file = argv[i];
    }

    char *sdl_base = SDL_GetBasePath();
    const char *base_dir = sdl_base ? sdl_base : "";

    /* Load 128K ROMs */
    uint8_t rom128_combined[32768];
    if (load_rom_file(base_dir, "roms/128.rom", rom128_combined, sizeof(rom128_combined)) ||
        load_rom_file(base_dir, "128.rom", rom128_combined, sizeof(rom128_combined))) {
        memcpy(zx.rom128[0], rom128_combined, 16384);
        memcpy(zx.rom128[1], rom128_combined + 16384, 16384);
        zx.has_rom128 = true;
    } else if ((load_rom_file(base_dir, "roms/128-0.rom", zx.rom128[0], 16384) ||
                load_rom_file(base_dir, "128-0.rom", zx.rom128[0], 16384)) &&
               (load_rom_file(base_dir, "roms/128-1.rom", zx.rom128[1], 16384) ||
                load_rom_file(base_dir, "128-1.rom", zx.rom128[1], 16384))) {
        zx.has_rom128 = true;
    }

    /* Load 48K ROM */
    if (load_rom_file(base_dir, "roms/48.rom", zx.rom48, 16384) ||
        load_rom_file(base_dir, "48.rom", zx.rom48, 16384)) {
        zx.has_rom48 = true;
    }

    if (requested_model == MODEL_128K && !zx.has_rom128) {
        fprintf(stderr, "Error: Could not load the 128K ROMs.\n");
        fprintf(stderr, "Expected roms/128.rom (32,768 bytes), or both\n");
        fprintf(stderr, "roms/128-0.rom and roms/128-1.rom (16,384 bytes each).\n");
        if (sdl_base) SDL_free(sdl_base);
        return 1;
    }
    if (requested_model == MODEL_48K && !zx.has_rom48) {
        fprintf(stderr, "Error: Could not open 'roms/48.rom' (16,384 bytes).\n");
        fprintf(stderr, "Place official Amstrad/Sinclair ROM dumps in the 'roms/' folder.\n");
        if (sdl_base) SDL_free(sdl_base);
        return 1;
    }

    zx_apply_model_roms(&zx, requested_model);

    z80_init(&zx.cpu);
    zx.cpu.userdata  = &zx;
    zx.cpu.mem_read  = zx_mem_read;
    zx.cpu.mem_write = zx_mem_write;
    zx.cpu.io_read   = zx_io_read;
    zx.cpu.io_write  = zx_io_write;
    zx_reset_machine(&zx);

    /* Initialize initial directory for F5 Program Selector */
    if (!get_cwd_utf8(menu.current_dir, sizeof(menu.current_dir))) {
        snprintf(menu.current_dir, sizeof(menu.current_dir), ".");
    }
    menu_scan_directory(&menu, menu.current_dir);
    if (menu.program_count == 0) {
        const char *subdirs[3] = { "programs", "games", "tapes" };
        for (int i = 0; i < 3; i++) {
            char candidate[MAX_PATH_BYTES];
            if (resolve_dir_utf8(menu.current_dir, subdirs[i], candidate, sizeof(candidate))) {
                menu_scan_directory(&menu, candidate);
                if (menu.program_count > 0) break;
                menu_scan_directory(&menu, ".");
            }
        }
    }

    if (media_file) {
        if (zx_run_program(&zx, media_file)) {
            printf("Running program: %s\n", media_file);
        }
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO) != 0) {
        fprintf(stderr, "SDL initialization failed: %s\n", SDL_GetError());
        if (sdl_base) SDL_free(sdl_base);
        free(zx.tap_data);
        return 1;
    }

    const char *title = (zx.model == MODEL_128K) ? "ZX Spectrum 128K" : "ZX Spectrum 48K";
    SDL_Window *win = SDL_CreateWindow(title,
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        TOTAL_W * 3, TOTAL_H * 3,
        SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_ALLOW_HIGHDPI);
    if (!win) {
        fprintf(stderr, "Could not create SDL window: %s\n", SDL_GetError());
        SDL_Quit();
        if (sdl_base) SDL_free(sdl_base);
        free(zx.tap_data);
        return 1;
    }

    SDL_Renderer *ren = SDL_CreateRenderer(win, -1,
        SDL_RENDERER_ACCELERATED | SDL_RENDERER_TARGETTEXTURE);
    if (!ren) {
        ren = SDL_CreateRenderer(win, -1, SDL_RENDERER_ACCELERATED);
    }
    if (!ren) {
        ren = SDL_CreateRenderer(win, -1, 0);
    }
    if (!ren) {
        fprintf(stderr, "Could not create SDL renderer: %s\n", SDL_GetError());
        SDL_DestroyWindow(win);
        SDL_Quit();
        if (sdl_base) SDL_free(sdl_base);
        free(zx.tap_data);
        return 1;
    }

    int output_w = TOTAL_W * 3, output_h = TOTAL_H * 3;
    if (SDL_GetRendererOutputSize(ren, &output_w, &output_h) != 0) {
        fprintf(stderr, "Could not get SDL renderer size: %s\n", SDL_GetError());
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
        if (sdl_base) SDL_free(sdl_base);
        free(zx.tap_data);
        return 1;
    }

    zx_prescale_t prescale;
    memset(&prescale, 0, sizeof(prescale));
    prescale.target_supported = (SDL_RenderTargetSupported(ren) == SDL_TRUE);

    zx_chrome_ui_t chrome;
    memset(&chrome, 0, sizeof(chrome));
    chrome.cursor_arrow = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_ARROW);
    chrome.cursor_hand  = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_HAND);

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "0");
    SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
        SDL_TEXTUREACCESS_STREAMING, TOTAL_W, TOTAL_H);
    SDL_Texture *osd_tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_ARGB8888,
        SDL_TEXTUREACCESS_STREAMING, OSD_W, OSD_H);

    int kb_w = 0, kb_h = 0;
    SDL_Texture *kb_tex = load_keyboard_texture(ren, base_dir, &kb_w, &kb_h);
    int tv_w = 0, tv_h = 0;
    SDL_Texture *tv_tex = load_tv_texture(ren, base_dir, &tv_w, &tv_h);
    zx_compute_chrome_layout(output_w, output_h, zx.model, false, tv_w, tv_h, &chrome);
    if (sdl_base) {
        SDL_free(sdl_base);
        sdl_base = NULL;
    }

    if (!tex || !osd_tex) {
        fprintf(stderr, "Could not create SDL textures: %s\n", SDL_GetError());
        zx_chrome_destroy(&chrome);
        if (tv_tex) SDL_DestroyTexture(tv_tex);
        if (kb_tex) SDL_DestroyTexture(kb_tex);
        if (osd_tex) SDL_DestroyTexture(osd_tex);
        if (tex) SDL_DestroyTexture(tex);
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
        free(zx.tap_data);
        return 1;
    }

    SDL_AudioSpec want = {0};
    want.freq = SAMPLE_RATE;
    want.format = AUDIO_S16SYS;
    want.channels = 1;
    want.samples = 512;

    SDL_AudioDeviceID audio_dev = SDL_OpenAudioDevice(NULL, 0, &want, NULL, 0);
    if (audio_dev == 0) {
        fprintf(stderr, "Could not open SDL audio device: %s\n", SDL_GetError());
        zx_chrome_destroy(&chrome);
        if (tv_tex) SDL_DestroyTexture(tv_tex);
        if (kb_tex) SDL_DestroyTexture(kb_tex);
        SDL_DestroyTexture(osd_tex);
        SDL_DestroyTexture(tex);
        SDL_DestroyRenderer(ren);
        SDL_DestroyWindow(win);
        SDL_Quit();
        free(zx.tap_data);
        return 1;
    }
    SDL_PauseAudioDevice(audio_dev, 0);

    static uint32_t pixels[TOTAL_W * TOTAL_H];
    static uint32_t osd_pixels[OSD_W * OSD_H];
    ui_mode_t ui_mode = UI_NONE;
    bool tv_mode = false;
    bool osd_dirty = true;
    bool running = true;
    uint64_t performance_frequency = SDL_GetPerformanceFrequency();
    uint64_t frame_duration = performance_frequency / 50;

    while (running) {
        uint64_t frame_start = SDL_GetPerformanceCounter();
        SDL_Event ev;
        while (SDL_PollEvent(&ev)) {
            if (ev.type == SDL_QUIT) {
                running = false;
            } else if (ev.type == SDL_KEYDOWN) {
                SDL_Keycode sym = ev.key.keysym.sym;

                /* Global function keys */
                if (sym == SDLK_F12 && ev.key.repeat == 0) {
                    running = false;
                    continue;
                }
                if (sym == SDLK_F11 && ev.key.repeat == 0) {
                    ui_mode = UI_NONE;
                    zx_reset_machine(&zx);
                    if (zx.tap_data) zx.tap_pos = 0;
                    SDL_ClearQueuedAudio(audio_dev);
                    continue;
                }
                if (sym == SDLK_F10 && ev.key.repeat == 0) {
                    if (tv_tex && tv_w > 0 && tv_h > 0) {
                        tv_mode = !tv_mode;
                        zx_compute_chrome_layout(output_w, output_h, zx.model,
                                                 tv_mode, tv_w, tv_h, &chrome);
                    }
                    continue;
                }
                if (sym == SDLK_F5 && ev.key.repeat == 0) {
                    zx_toggle_f5_menu(&zx, &menu, audio_dev, &ui_mode, &osd_dirty);
                    continue;
                }
                if (sym == SDLK_F8 && ev.key.repeat == 0) {
                    zx_clear_keys(&zx);
                    SDL_ClearQueuedAudio(audio_dev);
                    if (ui_mode == UI_KEYB_F8) {
                        ui_mode = UI_NONE;
                    } else {
                        ui_mode = UI_KEYB_F8;
                        osd_dirty = true;
                    }
                    continue;
                }

                /* Modal Overlay Controls */
                if (ui_mode == UI_MENU_F5) {
                    menu.status_msg[0] = '\0';
                    if (sym == SDLK_ESCAPE) {
                        ui_mode = UI_NONE;
                        zx_clear_keys(&zx);
                    } else if (sym == SDLK_UP) {
                        if (menu.count > 0) {
                            menu.selected = (menu.selected > 0) ? (menu.selected - 1) : (menu.count - 1);
                            menu_adjust_scroll(&menu);
                            osd_dirty = true;
                        }
                    } else if (sym == SDLK_DOWN) {
                        if (menu.count > 0) {
                            menu.selected = (menu.selected + 1 < menu.count) ? (menu.selected + 1) : 0;
                            menu_adjust_scroll(&menu);
                            osd_dirty = true;
                        }
                    } else if (sym == SDLK_PAGEUP || sym == SDLK_LEFT) {
                        menu.selected -= MENU_VISIBLE_ROWS;
                        menu_adjust_scroll(&menu);
                        osd_dirty = true;
                    } else if (sym == SDLK_PAGEDOWN || sym == SDLK_RIGHT) {
                        menu.selected += MENU_VISIBLE_ROWS;
                        menu_adjust_scroll(&menu);
                        osd_dirty = true;
                    } else if (sym == SDLK_HOME) {
                        menu.selected = 0;
                        menu_adjust_scroll(&menu);
                        osd_dirty = true;
                    } else if (sym == SDLK_END) {
                        menu.selected = menu.count - 1;
                        menu_adjust_scroll(&menu);
                        osd_dirty = true;
                    } else if (sym == SDLK_BACKSPACE) {
                        char parent[MAX_PATH_BYTES];
                        if (resolve_dir_utf8(menu.current_dir, "..", parent, sizeof(parent)) &&
                            str_icmp(parent, menu.current_dir) != 0) {
                            menu_scan_directory(&menu, parent);
                            osd_dirty = true;
                        }
                    } else if ((sym == SDLK_RETURN || sym == SDLK_KP_ENTER) && ev.key.repeat == 0) {
                        if (menu.selected >= 0 && menu.selected < menu.count) {
                            menu_entry_t chosen = menu.items[menu.selected];
                            if (chosen.kind == ENTRY_DIR) {
                                menu_scan_directory(&menu, chosen.full_path);
                                osd_dirty = true;
                            } else {
                                if (zx_run_program(&zx, chosen.full_path)) {
                                    ui_mode = UI_NONE;
                                    zx_clear_keys(&zx);
                                    SDL_ClearQueuedAudio(audio_dev);
                                } else {
                                    snprintf(menu.status_msg, sizeof(menu.status_msg),
                                             "Error: Could not load '%s'", chosen.name);
                                    osd_dirty = true;
                                }
                            }
                        }
                    }
                    continue;
                }

                if (ui_mode == UI_KEYB_F8) {
                    if (sym == SDLK_ESCAPE) {
                        ui_mode = UI_NONE;
                        zx_clear_keys(&zx);
                    }
                    continue;
                }

                zx_update_key(&zx, sym, true);
            } else if (ev.type == SDL_KEYUP) {
                if (ui_mode == UI_NONE) {
                    zx_update_key(&zx, ev.key.keysym.sym, false);
                }
            } else if (ev.type == SDL_MOUSEMOTION) {
                int mx, my;
                zx_map_window_to_output(win, output_w, output_h,
                                        ev.motion.x, ev.motion.y, &mx, &my);
                chrome.hovered = zx_hit_test_chrome(&chrome, mx, my);
                zx_chrome_update_cursor(&chrome);
            } else if (ev.type == SDL_MOUSEBUTTONDOWN) {
                if (ev.button.button == SDL_BUTTON_LEFT) {
                    int mx, my;
                    zx_map_window_to_output(win, output_w, output_h,
                                            ev.button.x, ev.button.y, &mx, &my);
                    chrome.hovered = zx_hit_test_chrome(&chrome, mx, my);
                    chrome.pressed = chrome.hovered;
                    zx_chrome_update_cursor(&chrome);
                }
            } else if (ev.type == SDL_MOUSEBUTTONUP) {
                if (ev.button.button == SDL_BUTTON_LEFT) {
                    int mx, my;
                    zx_map_window_to_output(win, output_w, output_h,
                                            ev.button.x, ev.button.y, &mx, &my);
                    chrome_btn_t hit = zx_hit_test_chrome(&chrome, mx, my);
                    chrome.hovered = hit;
                    if (hit != CHROME_BTN_NONE && hit == chrome.pressed) {
                        if (hit == CHROME_BTN_POWER) {
                            running = false;
                        } else if (hit == CHROME_BTN_MENU) {
                            zx_toggle_f5_menu(&zx, &menu, audio_dev, &ui_mode, &osd_dirty);
                        } else if (hit == CHROME_BTN_TV) {
                            if (tv_tex && tv_w > 0 && tv_h > 0) {
                                tv_mode = !tv_mode;
                                zx_compute_chrome_layout(output_w, output_h, zx.model,
                                                         tv_mode, tv_w, tv_h, &chrome);
                            }
                        }
                    }
                    chrome.pressed = CHROME_BTN_NONE;
                    zx_chrome_update_cursor(&chrome);
                }
            }
        }
        if (!running) break;

        if (SDL_GetMouseFocus() != win &&
            (chrome.hovered != CHROME_BTN_NONE || chrome.pressed != CHROME_BTN_NONE)) {
            chrome.hovered = CHROME_BTN_NONE;
            chrome.pressed = CHROME_BTN_NONE;
            zx_chrome_update_cursor(&chrome);
        }

        if (ui_mode == UI_NONE) {
            z80_set_int(&zx.cpu, true, 0xFF);

            uint32_t frame_cycles = 0;
            uint32_t next_sample_cycle = zx.tstates_per_frame / SAMPLES_PER_FRAME;
            zx.audio_pos = 0;
            int16_t ay_sample = 0;

            while (frame_cycles < zx.tstates_per_frame) {
                bool basic_rom_active = (zx.model == MODEL_48K) || (zx.rom_bank == 1);
                if (basic_rom_active && zx.tap_data != NULL && zx.tap_pos < zx.tap_size) {
                    if (zx.cpu.pc == 0x0556) {
                        zx_trap_tape_load(&zx, false);
                    } else if (zx.cpu.pc == 0x0562) {
                        zx_trap_tape_load(&zx, true);
                    }
                }

                uint32_t step = z80_step(&zx.cpu);
                frame_cycles += step;
                if (zx.model == MODEL_128K) {
                    ay_sample = ay_step(&zx.ay, step);
                }

                if (frame_cycles >= 32 && zx.cpu.int_line) {
                    z80_set_int(&zx.cpu, false, 0xFF);
                }

                while (frame_cycles >= next_sample_cycle && zx.audio_pos < SAMPLES_PER_FRAME) {
                    int32_t beeper = zx.speaker_level ? 4000 : 0;
                    int32_t mixed = beeper + ay_sample;
                    if (mixed > 32767) mixed = 32767;
                    if (mixed < -32768) mixed = -32768;
                    zx.audio_buf[zx.audio_pos++] = (int16_t)mixed;
                    next_sample_cycle += (zx.tstates_per_frame / SAMPLES_PER_FRAME);
                }
            }

            if (SDL_GetQueuedAudioSize(audio_dev) > sizeof(zx.audio_buf) * 2) {
                SDL_ClearQueuedAudio(audio_dev);
            }
            if (SDL_QueueAudio(audio_dev, zx.audio_buf,
                               zx.audio_pos * (uint32_t)sizeof(int16_t)) != 0) {
                fprintf(stderr, "Could not queue SDL audio: %s\n", SDL_GetError());
                running = false;
            }
            zx.frame_counter++;
        } else if (osd_dirty) {
            if (ui_mode == UI_MENU_F5) {
                zx_render_menu_osd(&zx, &menu, osd_pixels);
                SDL_UpdateTexture(osd_tex, NULL, osd_pixels, OSD_W * (int)sizeof(uint32_t));
            } else if (ui_mode == UI_KEYB_F8 && !kb_tex) {
                zx_render_keyb_fallback_osd(&zx, osd_pixels);
                SDL_UpdateTexture(osd_tex, NULL, osd_pixels, OSD_W * (int)sizeof(uint32_t));
            }
            osd_dirty = false;
        }

        zx_render_screen(&zx, pixels);
        SDL_UpdateTexture(tex, NULL, pixels, TOTAL_W * (int)sizeof(uint32_t));
        SDL_GetRendererOutputSize(ren, &output_w, &output_h);
        zx_render_tv(ren, tex, &prescale, &zx, &chrome, osd_tex, kb_tex, kb_w, kb_h,
                     tv_tex, tv_w, tv_h, tv_mode, ui_mode, output_w, output_h);

        uint64_t frame_elapsed = SDL_GetPerformanceCounter() - frame_start;
        if (frame_elapsed < frame_duration) {
            uint32_t delay_ms = (uint32_t)((frame_duration - frame_elapsed) * 1000 /
                                           performance_frequency);
            if (delay_ms > 0) SDL_Delay(delay_ms);
        }
    }

    free(zx.tap_data);
    SDL_CloseAudioDevice(audio_dev);
    zx_chrome_destroy(&chrome);
    if (prescale.tex) SDL_DestroyTexture(prescale.tex);
    if (tv_tex) SDL_DestroyTexture(tv_tex);
    if (kb_tex) SDL_DestroyTexture(kb_tex);
    SDL_DestroyTexture(osd_tex);
    SDL_DestroyTexture(tex);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
