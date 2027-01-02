// PS Vita multi-language launcher & LiveArea Language Manager (eboot.bin).
//
// Normal launch (LiveArea Start gate):
//   Reads ux0:data/<PKMNHG|PKMNSS|PKMNPT>/lang.cfg (auto|en|de|fr|es, plus it on PT),
//   detects ROM game code at 0x0C when set to auto, and hands off immediately via
//   sceAppMgrLoadExec() to app0:<game>_<lang>.self so only one language binary is loaded
//   into RAM (zero boot overhead).
//
// LiveArea tile launch (psla:-lang):
//   Opens a lightweight native 960x544 framebuffer UI letting the player
//   switch preferred language (Auto-Detect / EN / DE / FR / ES, plus IT on PT).

#include <psp2/appmgr.h>
#include <psp2/apputil.h>
#include <psp2/ctrl.h>
#include <psp2/display.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/touch.h>

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef VITA_GAME_PT
#define GAME_PREFIX      "pt"
#define TITLE_ID         "PKMNPT001"
#define GAME_TITLE       "POKEMON PLATINUM"
#define DATA_DIR         "ux0:data/PKMNPT"
#define PREFERRED_ROM_1  "ux0:data/PKMNPT/platinum.nds"
#define PREFERRED_ROM_2  "ux0:data/PKMNPT/roms/platinum.nds"
#define ACCENT_COLOR     0xFF5A5CE0u /* A8B8G8R8 Giratina crimson-platinum */
#define ACCENT_DIM       0xFF2D2E6Eu
#define NUM_LANGS        5
#elif defined(VITA_GAME_SS)
#define GAME_PREFIX      "ss"
#define TITLE_ID         "PKMNSS001"
#define GAME_TITLE       "POKEMON SOULSILVER"
#define DATA_DIR         "ux0:data/PKMNSS"
#define PREFERRED_ROM_1  "ux0:data/PKMNSS/soulsilver.nds"
#define PREFERRED_ROM_2  "ux0:data/PKMNSS/roms/soulsilver.nds"
#define ACCENT_COLOR     0xFFE0CBB8u /* A8B8G8R8 silver-blue */
#define ACCENT_DIM       0xFF6B5A4Eu
#define NUM_LANGS        4
#else
#define GAME_PREFIX      "hg"
#define TITLE_ID         "PKMNHG001"
#define GAME_TITLE       "POKEMON HEARTGOLD"
#define DATA_DIR         "ux0:data/PKMNHG"
#define PREFERRED_ROM_1  "ux0:data/PKMNHG/heartgold.nds"
#define PREFERRED_ROM_2  "ux0:data/PKMNHG/roms/heartgold.nds"
#define ACCENT_COLOR     0xFF4CB6E5u /* A8B8G8R8 gold */
#define ACCENT_DIM       0xFF285C75u
#define NUM_LANGS        4
#endif

#define NUM_ROWS         (NUM_LANGS + 1)
#define MODE_AUTO        0

#ifdef VITA_GAME_PT
static const char* const kLangCodes[NUM_LANGS] = { "en", "de", "fr", "es", "it" };
static const char* const kLangLabels[NUM_LANGS] = {
    "ENGLISH (EN)", "DEUTSCH (DE)", "FRANCAIS (FR)", "ESPANOL (ES)", "ITALIANO (IT)"
};
static const char kLangRomChars[NUM_LANGS] = { 'E', 'D', 'F', 'S', 'I' };
#else
static const char* const kLangCodes[NUM_LANGS] = { "en", "de", "fr", "es" };
static const char* const kLangLabels[NUM_LANGS] = {
    "ENGLISH (EN)", "DEUTSCH (DE)", "FRANCAIS (FR)", "ESPANOL (ES)"
};
static const char kLangRomChars[NUM_LANGS] = { 'E', 'D', 'F', 'S' };
#endif

#define LANG_CFG_PATH    DATA_DIR "/lang.cfg"

#define FB_W             960
#define FB_H             544
#define FB_PIXELS        (FB_W * FB_H)
#define FB_BYTES         (FB_PIXELS * 4)

typedef struct LangState {
    int installed[NUM_LANGS];
    uint64_t self_size[NUM_LANGS];
    int rom_found[NUM_LANGS];
    char rom_file[NUM_LANGS][260];
    int mode;            /* 0 = AUTO, 1..NUM_LANGS = forced lang */
    int auto_lang_idx;   /* 0..NUM_LANGS-1 resolved for auto */
    char auto_code[5];
    char auto_rom[512];
} LangState;

static int file_stat_size(const char* path, uint64_t* out_size)
{
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) return 0;
    if (SCE_S_ISDIR(st.st_mode)) return 0;
    if (out_size) *out_size = (uint64_t)st.st_size;
    return 1;
}

static int file_installed_self(const char* path, uint64_t* out_size)
{
    uint64_t sz = 0;
    if (!file_stat_size(path, &sz) || sz <= 1024) return 0;
    if (out_size) *out_size = sz;
    return 1;
}

static int file_exists(const char* path)
{
    return file_stat_size(path, NULL);
}

static int ends_with_nds(const char* name)
{
    size_t len = strlen(name);
    if (len < 4) return 0;
    const char* ext = name + (len - 4);
    return ext[0] == '.' &&
           tolower((unsigned char)ext[1]) == 'n' &&
           tolower((unsigned char)ext[2]) == 'd' &&
           tolower((unsigned char)ext[3]) == 's';
}

static int read_game_code(const char* rom_path, char code[5])
{
    SceUID fd = sceIoOpen(rom_path, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    unsigned char hdr[16];
    int n = sceIoRead(fd, hdr, sizeof(hdr));
    sceIoClose(fd);
    if (n != (int)sizeof(hdr)) return 0;
    memcpy(code, hdr + 0x0C, 4);
    code[4] = '\0';
    return 1;
}

static int code_matches_game(const char code[5])
{
#ifdef VITA_GAME_PT
    return code[0] == 'C' && code[1] == 'P' && code[2] == 'U';
#else
    return code[0] == 'I' && code[1] == 'P' && (code[2] == 'K' || code[2] == 'G');
#endif
}

static int lang_idx_from_code(const char code[5])
{
    if (code_matches_game(code))
    {
        for (int i = 0; i < NUM_LANGS; i++)
            if (code[3] == kLangRomChars[i]) return i;
    }
    return 0;
}

static int find_sorted_first_nds(const char* dir, char* out, size_t out_sz)
{
    SceUID dfd = sceIoDopen(dir);
    if (dfd < 0) return 0;

    SceIoDirent entry;
    char best[256];
    best[0] = '\0';
    int found = 0;

    for (;;)
    {
        memset(&entry, 0, sizeof(entry));
        if (sceIoDread(dfd, &entry) <= 0) break;
        if (entry.d_name[0] == '.' || entry.d_name[0] == '\0') continue;
        if (SCE_S_ISDIR(entry.d_stat.st_mode)) continue;
        if (!ends_with_nds(entry.d_name)) continue;
        if (!found || strcmp(entry.d_name, best) < 0)
        {
            snprintf(best, sizeof(best), "%s", entry.d_name);
            found = 1;
        }
    }
    sceIoDclose(dfd);

    if (found) snprintf(out, out_sz, "%s/%s", dir, best);
    return found;
}

static int find_rom_path(char* out, size_t out_sz)
{
    if (file_exists(PREFERRED_ROM_1)) { snprintf(out, out_sz, "%s", PREFERRED_ROM_1); return 1; }
    if (file_exists(PREFERRED_ROM_2)) { snprintf(out, out_sz, "%s", PREFERRED_ROM_2); return 1; }
    if (find_sorted_first_nds(DATA_DIR "/roms", out, out_sz)) return 1;
    if (find_sorted_first_nds(DATA_DIR, out, out_sz)) return 1;
    return 0;
}

static void scan_dir_roms(const char* dir, LangState* st)
{
    SceUID dfd = sceIoDopen(dir);
    if (dfd < 0) return;

    SceIoDirent entry;
    for (;;)
    {
        memset(&entry, 0, sizeof(entry));
        if (sceIoDread(dfd, &entry) <= 0) break;
        if (entry.d_name[0] == '.' || entry.d_name[0] == '\0') continue;
        if (SCE_S_ISDIR(entry.d_stat.st_mode)) continue;
        if (!ends_with_nds(entry.d_name)) continue;

        char full[512];
        char code[5] = {0};
        snprintf(full, sizeof(full), "%s/%s", dir, entry.d_name);
        if (!read_game_code(full, code)) continue;
        if (code_matches_game(code))
        {
            for (int i = 0; i < NUM_LANGS; i++)
            {
                if (code[3] == kLangRomChars[i] && !st->rom_found[i])
                {
                    st->rom_found[i] = 1;
                    snprintf(st->rom_file[i], sizeof(st->rom_file[i]), "%s", entry.d_name);
                }
            }
        }
    }
    sceIoDclose(dfd);
}

static int read_lang_mode(void)
{
    SceUID fd = sceIoOpen(LANG_CFG_PATH, SCE_O_RDONLY, 0);
    if (fd < 0) return MODE_AUTO;
    char buf[128];
    int n = sceIoRead(fd, buf, sizeof(buf) - 1);
    sceIoClose(fd);
    if (n <= 0) return MODE_AUTO;
    buf[n] = '\0';
    for (int i = 0; i < NUM_LANGS; i++)
    {
        char pat[16];
        snprintf(pat, sizeof(pat), "mode=%s", kLangCodes[i]);
        if (strstr(buf, pat)) return i + 1;
    }
    return MODE_AUTO;
}

static int write_lang_mode(int mode)
{
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA_DIR, 0777);
    SceUID fd = sceIoOpen(LANG_CFG_PATH, SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return fd;
    const char* name = (mode >= 1 && mode <= NUM_LANGS) ? kLangCodes[mode - 1] : "auto";
    char buf[64];
    int len = snprintf(buf, sizeof(buf), "mode=%s\n", name);
    int wr = (len > 0) ? sceIoWrite(fd, buf, (SceSize)len) : -1;
    sceIoClose(fd);
    return (wr == len) ? 0 : (wr < 0 ? wr : -1);
}

static void refresh_lang_state(LangState* st)
{
    memset(st, 0, sizeof(*st));
    st->mode = read_lang_mode();
    for (int i = 0; i < NUM_LANGS; i++)
    {
        char p[128];
        snprintf(p, sizeof(p), "app0:%s_%s.self", GAME_PREFIX, kLangCodes[i]);
        st->installed[i] = file_installed_self(p, &st->self_size[i]);
    }
    scan_dir_roms(DATA_DIR, st);
    scan_dir_roms(DATA_DIR "/roms", st);

    if (find_rom_path(st->auto_rom, sizeof(st->auto_rom)) && read_game_code(st->auto_rom, st->auto_code))
        st->auto_lang_idx = lang_idx_from_code(st->auto_code);
    else
        st->auto_lang_idx = 0;

    if (!st->installed[st->auto_lang_idx])
    {
        for (int i = 0; i < NUM_LANGS; i++)
            if (st->installed[i]) { st->auto_lang_idx = i; break; }
    }
}

static int resolve_target_lang(const LangState* st)
{
    if (st->mode >= 1 && st->mode <= NUM_LANGS && st->installed[st->mode - 1])
        return st->mode - 1;
    if (st->installed[st->auto_lang_idx])
        return st->auto_lang_idx;
    for (int i = 0; i < NUM_LANGS; i++)
        if (st->installed[i]) return i;
    return 0;
}

static void write_launcher_log(const char* rom_path, const char* code, int mode, const char* target_self, int rc)
{
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA_DIR, 0777);
    SceUID fd = sceIoOpen(DATA_DIR "/launcher.log",
                          SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return;
    const char* mode_s = (mode >= 1 && mode <= NUM_LANGS) ? kLangCodes[mode - 1] : "auto";
    char buf[768];
    int len = snprintf(buf, sizeof(buf),
                       "[launcher] game=%s mode=%s rom=%s code=%s target=%s rc=0x%08x\n",
                       GAME_PREFIX,
                       mode_s,
                       rom_path[0] ? rom_path : "(none)",
                       code[0] ? code : "(none)",
                       target_self,
                       (unsigned)rc);
    if (len > 0)
    {
        if (len >= (int)sizeof(buf)) len = (int)sizeof(buf) - 1;
        sceIoWrite(fd, buf, (SceSize)len);
    }
    sceIoClose(fd);
}

static int check_livearea_lang_arg(void)
{
    char app_param[1024];
    memset(app_param, 0, sizeof(app_param));
    if (sceAppMgrGetAppParam(app_param) == 0)
    {
        app_param[sizeof(app_param) - 1] = '\0';
        if (strstr(app_param, "lang") != NULL)
            return 1;
    }

    SceAppUtilInitParam init_param;
    SceAppUtilBootParam boot_param;
    memset(&init_param, 0, sizeof(init_param));
    memset(&boot_param, 0, sizeof(boot_param));
    if (sceAppUtilInit(&init_param, &boot_param) == 0)
    {
        SceAppUtilAppEventParam ev;
        memset(&ev, 0, sizeof(ev));
        int found = 0;
        if (sceAppUtilReceiveAppEvent(&ev) == 0)
        {
            char la_arg[1024];
            memset(la_arg, 0, sizeof(la_arg));
            if (sceAppUtilAppEventParseLiveArea(&ev, la_arg) == 0)
            {
                la_arg[sizeof(la_arg) - 1] = '\0';
                if (strstr(la_arg, "lang") != NULL)
                    found = 1;
            }
        }
        sceAppUtilShutdown();
        if (found) return 1;
    }
    return 0;
}

/* ---------------- Compact 5x7 ASCII bitmap font (uppercase, digits, punctuation) ---------------- */
typedef struct Glyph5x7 {
    char ch;
    uint8_t rows[7]; /* lower 5 bits: bit4=left .. bit0=right */
} Glyph5x7;

static const Glyph5x7 kFont[] = {
    {'A', {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'B', {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
    {'C', {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}},
    {'D', {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C}},
    {'E', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}},
    {'F', {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
    {'G', {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F}},
    {'H', {0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
    {'I', {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}},
    {'J', {0x07,0x02,0x02,0x02,0x12,0x12,0x0C}},
    {'K', {0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
    {'L', {0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
    {'M', {0x11,0x1B,0x15,0x15,0x11,0x11,0x11}},
    {'N', {0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
    {'O', {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}},
    {'P', {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
    {'Q', {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}},
    {'R', {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
    {'S', {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}},
    {'T', {0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
    {'U', {0x11,0x11,0x11,0x11,0x11,0x11,0x0E}},
    {'V', {0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
    {'W', {0x11,0x11,0x11,0x15,0x15,0x1B,0x11}},
    {'X', {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
    {'Y', {0x11,0x11,0x0A,0x04,0x04,0x04,0x04}},
    {'Z', {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
    {'0', {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}},
    {'1', {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
    {'2', {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}},
    {'3', {0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}},
    {'4', {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}},
    {'5', {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
    {'6', {0x0E,0x10,0x10,0x1E,0x11,0x11,0x0E}},
    {'7', {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
    {'8', {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}},
    {'9', {0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E}},
    {':', {0x00,0x04,0x04,0x00,0x04,0x04,0x00}},
    {'.', {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}},
    {',', {0x00,0x00,0x00,0x00,0x04,0x04,0x08}},
    {'-', {0x00,0x00,0x00,0x1F,0x00,0x00,0x00}},
    {'_', {0x00,0x00,0x00,0x00,0x00,0x00,0x1F}},
    {'/', {0x01,0x01,0x02,0x04,0x08,0x10,0x10}},
    {'(', {0x02,0x04,0x08,0x08,0x08,0x04,0x02}},
    {')', {0x08,0x04,0x02,0x02,0x02,0x04,0x08}},
    {'[', {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E}},
    {']', {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E}},
    {'!', {0x04,0x04,0x04,0x04,0x04,0x00,0x04}},
    {'?', {0x0E,0x11,0x01,0x02,0x04,0x00,0x04}},
    {'>', {0x10,0x08,0x04,0x02,0x04,0x08,0x10}},
    {'<', {0x02,0x04,0x08,0x10,0x08,0x04,0x02}},
    {'+', {0x00,0x04,0x04,0x1F,0x04,0x04,0x00}},
    {'*', {0x00,0x15,0x0E,0x1F,0x0E,0x15,0x00}},
};

static const uint8_t* find_glyph(char ch)
{
    char u = (char)toupper((unsigned char)ch);
    for (size_t i = 0; i < sizeof(kFont) / sizeof(kFont[0]); i++)
        if (kFont[i].ch == u) return kFont[i].rows;
    return NULL;
}

static void fill_rect(uint32_t* fb, int x, int y, int w, int h, uint32_t col)
{
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > FB_W) w = FB_W - x;
    if (y + h > FB_H) h = FB_H - y;
    if (w <= 0 || h <= 0) return;
    for (int py = y; py < y + h; py++)
    {
        uint32_t* row = fb + py * FB_W + x;
        for (int px = 0; px < w; px++) row[px] = col;
    }
}

static void draw_frame(uint32_t* fb, int x, int y, int w, int h, int t, uint32_t col)
{
    fill_rect(fb, x, y, w, t, col);
    fill_rect(fb, x, y + h - t, w, t, col);
    fill_rect(fb, x, y, t, h, col);
    fill_rect(fb, x + w - t, y, t, h, col);
}

static void draw_text(uint32_t* fb, int x, int y, int scale, uint32_t col, const char* s)
{
    int cx = x;
    for (; *s; s++)
    {
        if (*s == ' ') { cx += 6 * scale; continue; }
        const uint8_t* rows = find_glyph(*s);
        if (rows)
        {
            for (int r = 0; r < 7; r++)
            {
                uint8_t bits = rows[r];
                for (int c = 0; c < 5; c++)
                {
                    if (bits & (1u << (4 - c)))
                        fill_rect(fb, cx + c * scale, y + r * scale, scale, scale, col);
                }
            }
        }
        cx += 6 * scale;
        if (cx >= FB_W - 12) break;
    }
}

/* Returns 1 to launch game immediately, 0 to exit back to LiveArea. */
static int run_lang_manager_ui(LangState* st)
{
    const SceSize fb_total = (SceSize)((2u * FB_BYTES + 0x3FFFFu) & ~0x3FFFFu);
    SceUID mem_uid = sceKernelAllocMemBlock("lang_fb", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, fb_total, NULL);
    if (mem_uid < 0)
        return 0;

    void* mem_base = NULL;
    if (sceKernelGetMemBlockBase(mem_uid, &mem_base) < 0 || !mem_base)
    {
        sceKernelFreeMemBlock(mem_uid);
        return 0;
    }

    uint32_t* fbs[2] = { (uint32_t*)mem_base, (uint32_t*)((uint8_t*)mem_base + FB_BYTES) };
    int cur_fb = 0;

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);

    int cursor = st->mode; /* 0..NUM_ROWS-1 */
    char toast[128] = "SELECT YOUR PREFERRED LANGUAGE AND PRESS START TO PLAY";
    uint32_t toast_col = 0xFFD0D8E0u;

    uint32_t prev_btn = 0xFFFFFFFFu; /* ignore buttons held during launch */
    int prev_touch = 0;
    int launch_now = 0;
    int running = 1;

    while (running)
    {
        SceCtrlData pad;
        memset(&pad, 0, sizeof(pad));
        sceCtrlPeekBufferPositive(0, &pad, 1);
        uint32_t pressed = pad.buttons & ~prev_btn;
        prev_btn = pad.buttons;

        /* Touch support: tap language rows */
        SceTouchData td;
        memset(&td, 0, sizeof(td));
        sceTouchPeek(SCE_TOUCH_PORT_FRONT, &td, 1);
        int touch_down = (td.reportNum > 0);
        int touch_tap = touch_down && !prev_touch;
        int ty = touch_down ? (td.report[0].y / 2) : -1;
        prev_touch = touch_down;

        const int row_y0 = (NUM_ROWS > 4) ? 108 : 112;
        const int row_step = (NUM_ROWS > 4) ? 49 : 72;
        const int row_h = (NUM_ROWS > 4) ? 42 : 60;
        const int row_ty = (NUM_ROWS > 4) ? 13 : 22;

        if (touch_tap && ty >= row_y0 && ty < row_y0 + NUM_ROWS * row_step)
        {
            int row = (ty - row_y0) / row_step;
            if (row >= 0 && row < NUM_ROWS)
            {
                if (cursor == row) pressed |= SCE_CTRL_CROSS;
                else cursor = row;
            }
        }

        if (pressed & SCE_CTRL_UP)
            cursor = (cursor + NUM_ROWS - 1) % NUM_ROWS;
        else if (pressed & SCE_CTRL_DOWN)
            cursor = (cursor + 1) % NUM_ROWS;

        if (pressed & SCE_CTRL_CROSS)
        {
            if (cursor == 0)
            {
                int wrc = write_lang_mode(MODE_AUTO);
                if (wrc == 0)
                {
                    st->mode = MODE_AUTO;
                    snprintf(toast, sizeof(toast), "SAVED: AUTO-DETECT (WILL LAUNCH %s)",
                             kLangLabels[resolve_target_lang(st)]);
                    toast_col = 0xFF70E890u;
                }
                else
                {
                    snprintf(toast, sizeof(toast), "SAVE FAILED (0x%08X)", (unsigned)wrc);
                    toast_col = 0xFF6070FFu;
                }
            }
            else
            {
                int idx = cursor - 1;
                if (!st->installed[idx])
                {
                    snprintf(toast, sizeof(toast), "%s BINARY NOT FOUND", kLangLabels[idx]);
                    toast_col = 0xFF6070FFu;
                }
                else
                {
                    int wrc = write_lang_mode(cursor);
                    if (wrc == 0)
                    {
                        st->mode = cursor;
                        snprintf(toast, sizeof(toast), "SAVED: %s", kLangLabels[idx]);
                        toast_col = 0xFF70E890u;
                    }
                    else
                    {
                        snprintf(toast, sizeof(toast), "SAVE FAILED (0x%08X)", (unsigned)wrc);
                        toast_col = 0xFF6070FFu;
                    }
                }
            }
        }
        else if (pressed & SCE_CTRL_START)
        {
            launch_now = 1;
            running = 0;
        }
        else if (pressed & SCE_CTRL_CIRCLE)
        {
            launch_now = 0;
            running = 0;
        }

        /* ---------------- Render Frame ---------------- */
        uint32_t* fb = fbs[cur_fb];
        fill_rect(fb, 0, 0, FB_W, FB_H, 0xFF181410u);

        /* Top bar */
        fill_rect(fb, 0, 0, FB_W, 68, 0xFF241E18u);
        fill_rect(fb, 0, 66, FB_W, 2, ACCENT_COLOR);
        draw_text(fb, 48, 22, 3, ACCENT_COLOR, GAME_TITLE " - LANGUAGES");
#ifndef VITA_RELEASE_VERSION_STR
#define VITA_RELEASE_VERSION_STR "v1.0.0"
#endif
        {
            char ver_buf[24];
            size_t vi = 0;
            const char* vs = VITA_RELEASE_VERSION_STR;
            while (vs[vi] && vi + 1 < sizeof(ver_buf))
            {
                ver_buf[vi] = (char)toupper((unsigned char)vs[vi]);
                vi++;
            }
            ver_buf[vi] = '\0';
            draw_text(fb, 816, 28, 2, 0xFFB0B8C0u, ver_buf);
        }

        /* Section subtitle */
        draw_text(fb, 52, 84, 2, 0xFFC0C8D0u, "SWITCH LANGUAGE");

        /* Language rows */
        for (int r = 0; r < NUM_ROWS; r++)
        {
            int ry = row_y0 + r * row_step;
            int sel = (cursor == r);
            int active = (st->mode == r);
            fill_rect(fb, 48, ry, 864, row_h, sel ? 0xFF342C22u : 0xFF221E1Au);
            draw_frame(fb, 48, ry, 864, row_h, sel ? 3 : 1, sel ? ACCENT_COLOR : 0xFF3E3A36u);

            char left[96];
            char right[96];
            if (r == 0)
            {
                snprintf(left, sizeof(left), "%s AUTO-DETECT (FROM ROM)", sel ? ">" : " ");
                snprintf(right, sizeof(right), "-> %s%s",
                         kLangLabels[st->auto_lang_idx], active ? " [ACTIVE]" : "");
            }
            else
            {
                int idx = r - 1;
                snprintf(left, sizeof(left), "%s %s", sel ? ">" : " ", kLangLabels[idx]);
                if (st->installed[idx])
                {
                    snprintf(right, sizeof(right), "%s%s",
                             st->rom_found[idx] ? "ROM OK" : "NO ROM",
                             active ? " [ACTIVE]" : "");
                }
                else
                {
                    snprintf(right, sizeof(right), "[MISSING]");
                }
            }
            uint32_t lcol = (r > 0 && !st->installed[r - 1]) ? 0xFF707478u : (sel ? 0xFFFFFFFFu : 0xFFD8DCE0u);
            uint32_t rcol = active ? 0xFF70E890u : (r > 0 && !st->installed[r - 1] ? 0xFF6070FFu : 0xFFB0B8C0u);
            draw_text(fb, 66, ry + row_ty, 2, lcol, left);
            draw_text(fb, 510, ry + row_ty, 2, rcol, right);
        }

        /* Status banner */
        fill_rect(fb, 48, 416, 864, 48, 0xFF201C18u);
        draw_frame(fb, 48, 416, 864, 48, 1, 0xFF3E3A36u);
        draw_text(fb, 64, 432, 2, toast_col, toast);

        /* Bottom controls legend */
        fill_rect(fb, 0, 486, FB_W, 58, 0xFF14100Cu);
        fill_rect(fb, 0, 486, FB_W, 2, 0xFF383430u);
        draw_text(fb, 48, 506, 2, 0xFFC8D0D8u,
                  "[X] SELECT     [START] LAUNCH GAME     [O] EXIT TO LIVEAREA");

        SceDisplayFrameBuf d;
        memset(&d, 0, sizeof(d));
        d.size = sizeof(d);
        d.base = fb;
        d.pitch = FB_W;
        d.pixelformat = SCE_DISPLAY_PIXELFORMAT_A8B8G8R8;
        d.width = FB_W;
        d.height = FB_H;
        sceDisplaySetFrameBuf(&d, SCE_DISPLAY_SETBUF_NEXTFRAME);
        sceDisplayWaitVblankStart();
        cur_fb ^= 1;
    }

    /* Detach display scanout from CDRAM block before freeing it. */
    sceDisplaySetFrameBuf(NULL, SCE_DISPLAY_SETBUF_NEXTFRAME);
    sceDisplayWaitVblankStart();
    sceKernelFreeMemBlock(mem_uid);
    return launch_now;
}

int main(void)
{
    LangState st;
    refresh_lang_state(&st);

    if (check_livearea_lang_arg())
    {
        int launch_now = run_lang_manager_ui(&st);
        if (!launch_now)
        {
            sceKernelExitProcess(0);
            return 0;
        }
        refresh_lang_state(&st);
    }

    int lang_idx = resolve_target_lang(&st);
    char target_self[128];
    snprintf(target_self, sizeof(target_self), "app0:%s_%s.self", GAME_PREFIX, kLangCodes[lang_idx]);
    if (!file_installed_self(target_self, NULL))
    {
        for (int i = 0; i < NUM_LANGS; i++)
        {
            char cand[128];
            snprintf(cand, sizeof(cand), "app0:%s_%s.self", GAME_PREFIX, kLangCodes[i]);
            if (file_installed_self(cand, NULL))
            {
                snprintf(target_self, sizeof(target_self), "%s", cand);
                break;
            }
        }
    }

    write_launcher_log(st.auto_rom, st.auto_code, st.mode, target_self, 0);

    int rc = sceAppMgrLoadExec(target_self, NULL, NULL);
    if (rc < 0)
    {
        char alt_self[140];
        snprintf(alt_self, sizeof(alt_self), "app0:/%s", target_self + 5);
        rc = sceAppMgrLoadExec(alt_self, NULL, NULL);
        write_launcher_log(st.auto_rom, st.auto_code, st.mode, alt_self, rc);
    }
    else
    {
        write_launcher_log(st.auto_rom, st.auto_code, st.mode, target_self, rc);
    }
    sceKernelExitProcess(rc);
    return 0;
}
