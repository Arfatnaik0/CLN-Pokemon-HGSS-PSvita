// Tiny PS Vita multi-language auto-detect launcher (eboot.bin).
// Inspects the 4-byte NDS ROM header game code at offset 0x0C in ux0:data/<PKMNHG|PKMNSS>/
// and hands off execution via sceAppMgrLoadExec() to the matching app0:<game>_<lang>.self
// so only one ~55 MB language binary is ever loaded into PS Vita RAM.

#include <psp2/appmgr.h>
#include <psp2/io/dirent.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>

#include <ctype.h>
#include <stdio.h>
#include <string.h>

#ifdef VITA_GAME_SS
#define GAME_PREFIX      "ss"
#define DATA_DIR         "ux0:data/PKMNSS"
#define PREFERRED_ROM_1  "ux0:data/PKMNSS/soulsilver.nds"
#define PREFERRED_ROM_2  "ux0:data/PKMNSS/roms/soulsilver.nds"
#define DEFAULT_SELF     "app0:ss_en.self"
#else
#define GAME_PREFIX      "hg"
#define DATA_DIR         "ux0:data/PKMNHG"
#define PREFERRED_ROM_1  "ux0:data/PKMNHG/heartgold.nds"
#define PREFERRED_ROM_2  "ux0:data/PKMNHG/roms/heartgold.nds"
#define DEFAULT_SELF     "app0:hg_en.self"
#endif

static int file_exists(const char* path)
{
    SceIoStat st;
    if (sceIoGetstat(path, &st) < 0) return 0;
    return !SCE_S_ISDIR(st.st_mode);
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
        if (sceIoDread(dfd, &entry) <= 0)
            break;
        if (entry.d_name[0] == '.' || entry.d_name[0] == '\0')
            continue;
        if (SCE_S_ISDIR(entry.d_stat.st_mode))
            continue;
        if (!ends_with_nds(entry.d_name))
            continue;
        if (!found || strcmp(entry.d_name, best) < 0)
        {
            snprintf(best, sizeof(best), "%s", entry.d_name);
            found = 1;
        }
    }
    sceIoDclose(dfd);

    if (found)
        snprintf(out, out_sz, "%s/%s", dir, best);
    return found;
}

static int find_rom_path(char* out, size_t out_sz)
{
    // Exact same precedence as VitaPlatform::Start() in vita/vita_main.cpp:
    // 1) preferred root ROM, 2) preferred roms/ ROM, 3) sorted roms/*.nds, 4) sorted root *.nds
    if (file_exists(PREFERRED_ROM_1))
    {
        snprintf(out, out_sz, "%s", PREFERRED_ROM_1);
        return 1;
    }
    if (file_exists(PREFERRED_ROM_2))
    {
        snprintf(out, out_sz, "%s", PREFERRED_ROM_2);
        return 1;
    }
    if (find_sorted_first_nds(DATA_DIR "/roms", out, out_sz))
        return 1;
    if (find_sorted_first_nds(DATA_DIR, out, out_sz))
        return 1;
    return 0;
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

static const char* select_lang_from_code(const char code[5])
{
    // HeartGold: IPKE (EN), IPKS (ES), IPKF (FR)
    // SoulSilver: IPGE (EN), IPGS (ES), IPGF (FR)
    if (code[0] == 'I' && code[1] == 'P' && (code[2] == 'K' || code[2] == 'G'))
    {
        switch (code[3])
        {
            case 'S': return "es";
            case 'F': return "fr";
            case 'E':
            default:  return "en";
        }
    }
    return "en";
}

static void write_launcher_log(const char* rom_path, const char* code, const char* target_self, int rc)
{
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir(DATA_DIR, 0777);
    SceUID fd = sceIoOpen(DATA_DIR "/launcher.log",
                          SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return;
    char buf[768];
    int len = snprintf(buf, sizeof(buf),
                       "[launcher] game=%s rom=%s code=%s target=%s rc=0x%08x\n",
                       GAME_PREFIX,
                       rom_path[0] ? rom_path : "(none)",
                       code[0] ? code : "(none)",
                       target_self,
                       (unsigned)rc);
    if (len > 0)
    {
        if (len >= (int)sizeof(buf))
            len = (int)sizeof(buf) - 1;
        sceIoWrite(fd, buf, (SceSize)len);
    }
    sceIoClose(fd);
}

int main(void)
{
    char rom_path[512] = {0};
    char code[5] = {0};
    char target_self[128];
    const char* lang = "en";

    if (find_rom_path(rom_path, sizeof(rom_path)) && read_game_code(rom_path, code))
        lang = select_lang_from_code(code);

    snprintf(target_self, sizeof(target_self), "app0:%s_%s.self", GAME_PREFIX, lang);
    if (!file_exists(target_self))
        snprintf(target_self, sizeof(target_self), "%s", DEFAULT_SELF);

    write_launcher_log(rom_path, code, target_self, 0);

    int rc = sceAppMgrLoadExec(target_self, NULL, NULL);
    // Belt-and-suspenders fallback: if app0:<name>.self failed, try app0:/<name>.self.
    if (rc < 0)
    {
        char alt_self[140];
        snprintf(alt_self, sizeof(alt_self), "app0:/%s", target_self + 5);
        rc = sceAppMgrLoadExec(alt_self, NULL, NULL);
        write_launcher_log(rom_path, code, alt_self, rc);
    }
    else
    {
        write_launcher_log(rom_path, code, target_self, rc);
    }
    sceKernelExitProcess(rc);
    return 0;
}
