// Tiny PS Vita multi-language auto-detect launcher (eboot.bin).
// Inspects the 4-byte NDS ROM header game code at offset 0x0C in ux0:data/<PKMNHG|PKMNSS>/
// and hands off execution via sceAppMgrLoadExec() to the matching app0:bin/<game>_<lang>.self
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
#define DEFAULT_SELF     "app0:bin/ss_en.self"
#else
#define GAME_PREFIX      "hg"
#define DATA_DIR         "ux0:data/PKMNHG"
#define PREFERRED_ROM_1  "ux0:data/PKMNHG/heartgold.nds"
#define PREFERRED_ROM_2  "ux0:data/PKMNHG/roms/heartgold.nds"
#define DEFAULT_SELF     "app0:bin/hg_en.self"
#endif

static int file_exists(const char* path)
{
    SceIoStat st;
    return sceIoGetstat(path, &st) >= 0;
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

static int find_first_nds(const char* dir, char* out, size_t out_sz)
{
    SceUID dfd = sceIoDopen(dir);
    if (dfd < 0) return 0;

    SceIoDirent entry;
    memset(&entry, 0, sizeof(entry));
    int found = 0;
    while (sceIoDread(dfd, &entry) > 0)
    {
        if (SCE_S_ISDIR(entry.d_stat.st_mode)) continue;
        if (ends_with_nds(entry.d_name))
        {
            snprintf(out, out_sz, "%s/%s", dir, entry.d_name);
            found = 1;
            break;
        }
        memset(&entry, 0, sizeof(entry));
    }
    sceIoDclose(dfd);
    return found;
}

static int find_rom_path(char* out, size_t out_sz)
{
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
    if (find_first_nds(DATA_DIR, out, out_sz))
        return 1;
    if (find_first_nds(DATA_DIR "/roms", out, out_sz))
        return 1;
    return 0;
}

static int read_game_code(const char* rom_path, char code[5])
{
    SceUID fd = sceIoOpen(rom_path, SCE_O_RDONLY, 0);
    if (fd < 0) return 0;
    if (sceIoLseek(fd, 0x0C, SCE_SEEK_SET) < 0)
    {
        sceIoClose(fd);
        return 0;
    }
    int n = sceIoRead(fd, code, 4);
    sceIoClose(fd);
    if (n != 4) return 0;
    code[4] = '\0';
    return 1;
}

static const char* select_lang_from_code(const char code[5])
{
    // HeartGold: IPKE (EN), IPKS (ES), IPKF (FR), IPKI (IT), IPKD (DE)
    // SoulSilver: IPGE (EN), IPGS (ES), IPGF (FR), IPGI (IT), IPGD (DE)
    if (code[0] == 'I' && code[1] == 'P' && (code[2] == 'K' || code[2] == 'G'))
    {
        switch (code[3])
        {
            case 'S': return "es";
            case 'F': return "fr";
            case 'I': return "it";
            case 'D': return "de";
            case 'E':
            default:  return "en";
        }
    }
    return "en";
}

static void write_launcher_log(const char* rom_path, const char* code, const char* target_self, int rc)
{
    sceIoMkdir(DATA_DIR, 0777);
    SceUID fd = sceIoOpen(DATA_DIR "/launcher.log",
                          SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd < 0) return;
    char buf[512];
    int len = snprintf(buf, sizeof(buf),
                       "[launcher] game=%s rom=%s code=%s target=%s rc=0x%08x\n",
                       GAME_PREFIX,
                       rom_path[0] ? rom_path : "(none)",
                       code[0] ? code : "(none)",
                       target_self,
                       (unsigned)rc);
    if (len > 0)
        sceIoWrite(fd, buf, (SceSize)len);
    sceIoClose(fd);
}

int main(void)
{
    char rom_path[256] = {0};
    char code[5] = {0};
    char target_self[128];
    const char* lang = "en";

    if (find_rom_path(rom_path, sizeof(rom_path)) && read_game_code(rom_path, code))
        lang = select_lang_from_code(code);

    snprintf(target_self, sizeof(target_self), "app0:bin/%s_%s.self", GAME_PREFIX, lang);
    if (!file_exists(target_self))
        snprintf(target_self, sizeof(target_self), "%s", DEFAULT_SELF);

    write_launcher_log(rom_path, code, target_self, 0);

    int rc = sceAppMgrLoadExec(target_self, NULL, NULL);
    // Only reached if sceAppMgrLoadExec fails.
    write_launcher_log(rom_path, code, target_self, rc);
    sceKernelExitProcess(rc);
    return 0;
}
