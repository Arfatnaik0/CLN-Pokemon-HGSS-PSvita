// SPDX-License-Identifier: GPL-3.0-or-later
// Modified 2026 for PS Vita port (adapted from Grarak/DSVita, GPLv3).
/*
    HLE ARM7 + Nitro Sound Driver for DS titles (adapted from Grarak/DSVita GPLv3).
*/
#include "ARM7HLE.h"
#include "NDS.h"
#include "NDSCart.h"
#include "Platform.h"
#include "RTC.h"
#include "SPI.h"
#include "SPI_Firmware.h"
#include "SPU.h"
#include "Savestate.h"
#ifdef __vita__
#include "vita_diag.h"
#endif

#include <algorithm>
#include <cstring>

namespace melonDS
{

// Status flag bit masks for Nitro Sound structures
static constexpr u8 CH_ACTIVE      = 1 << 0;
static constexpr u8 CH_START       = 1 << 1;
static constexpr u8 CH_AUTO_SWEEP  = 1 << 2;
static constexpr u8 CH_SYNC_START  = 1 << 3;
static constexpr u8 CH_SYNC_STOP   = 1 << 4;
static constexpr u8 CH_SYNC_TIMER  = 1 << 5;
static constexpr u8 CH_SYNC_VOL    = 1 << 6;
static constexpr u8 CH_SYNC_PAN    = 1 << 7;
static constexpr u8 CH_SYNC_MASK   = CH_SYNC_START | CH_SYNC_STOP | CH_SYNC_TIMER | CH_SYNC_VOL | CH_SYNC_PAN;

static constexpr u8 SEQ_ACTIVE     = 1 << 0;
static constexpr u8 SEQ_PREPARED   = 1 << 1;
static constexpr u8 SEQ_PAUSED     = 1 << 2;

static constexpr u8 TRK_ACTIVE           = 1 << 0;
static constexpr u8 TRK_NOTE_WAIT        = 1 << 1;
static constexpr u8 TRK_MUTED            = 1 << 2;
static constexpr u8 TRK_TIE              = 1 << 3;
static constexpr u8 TRK_NOTE_FINISH_WAIT = 1 << 4;
static constexpr u8 TRK_PORTAMENTO       = 1 << 5;
static constexpr u8 TRK_CMP              = 1 << 6;
static constexpr u8 TRK_CHAN_MASK        = 1 << 7;

static constexpr u32 SOUND_CMD_CYCLES = 174592;
static constexpr u32 MS_CYCLES = 34418;

static constexpr s16 kBaseVolumeTable[128] = {
    -0x8000, -0x02D2, -0x02D1, -0x028B, -0x0259, -0x0232, -0x0212, -0x01F7, -0x01E0, -0x01CC, -0x01BA, -0x01A9, -0x019A, -0x018C, -0x017F, -0x0173,
    -0x0168, -0x015D, -0x0153, -0x014A, -0x0141, -0x0139, -0x0131, -0x0129, -0x0121, -0x011A, -0x0114, -0x010D, -0x0107, -0x0101, -0x00FB, -0x00F5,
    -0x00EF, -0x00EA, -0x00E5, -0x00E0, -0x00DB, -0x00D6, -0x00D2, -0x00CD, -0x00C9, -0x00C4, -0x00C0, -0x00BC, -0x00B8, -0x00B4, -0x00B0, -0x00AD,
    -0x00A9, -0x00A5, -0x00A2, -0x009E, -0x009B, -0x0098, -0x0095, -0x0091, -0x008E, -0x008B, -0x0088, -0x0085, -0x0082, -0x007F, -0x007D, -0x007A,
    -0x0077, -0x0074, -0x0072, -0x006F, -0x006D, -0x006A, -0x0067, -0x0065, -0x0063, -0x0060, -0x005E, -0x005B, -0x0059, -0x0057, -0x0055, -0x0052,
    -0x0050, -0x004E, -0x004C, -0x004A, -0x0048, -0x0046, -0x0044, -0x0042, -0x0040, -0x003E, -0x003C, -0x003A, -0x0038, -0x0036, -0x0034, -0x0032,
    -0x0031, -0x002F, -0x002D, -0x002B, -0x002A, -0x0028, -0x0026, -0x0024, -0x0023, -0x0021, -0x001F, -0x001E, -0x001C, -0x001B, -0x0019, -0x0017,
    -0x0016, -0x0014, -0x0013, -0x0011, -0x0010, -0x000E, -0x000D, -0x000B, -0x000A, -0x0008, -0x0007, -0x0006, -0x0004, -0x0003, -0x0001, 0x0000,
};

static constexpr u16 kPitchTable[768] = {
    0x0000, 0x003B, 0x0076, 0x00B2, 0x00ED, 0x0128, 0x0164, 0x019F, 0x01DB, 0x0217, 0x0252, 0x028E, 0x02CA, 0x0305, 0x0341, 0x037D, 0x03B9, 0x03F5, 0x0431, 0x046E, 0x04AA, 0x04E6, 0x0522, 0x055F,
    0x059B, 0x05D8, 0x0614, 0x0651, 0x068D, 0x06CA, 0x0707, 0x0743, 0x0780, 0x07BD, 0x07FA, 0x0837, 0x0874, 0x08B1, 0x08EF, 0x092C, 0x0969, 0x09A7, 0x09E4, 0x0A21, 0x0A5F, 0x0A9C, 0x0ADA, 0x0B18,
    0x0B56, 0x0B93, 0x0BD1, 0x0C0F, 0x0C4D, 0x0C8B, 0x0CC9, 0x0D07, 0x0D45, 0x0D84, 0x0DC2, 0x0E00, 0x0E3F, 0x0E7D, 0x0EBC, 0x0EFA, 0x0F39, 0x0F78, 0x0FB6, 0x0FF5, 0x1034, 0x1073, 0x10B2, 0x10F1,
    0x1130, 0x116F, 0x11AE, 0x11EE, 0x122D, 0x126C, 0x12AC, 0x12EB, 0x132B, 0x136B, 0x13AA, 0x13EA, 0x142A, 0x146A, 0x14A9, 0x14E9, 0x1529, 0x1569, 0x15AA, 0x15EA, 0x162A, 0x166A, 0x16AB, 0x16EB,
    0x172C, 0x176C, 0x17AD, 0x17ED, 0x182E, 0x186F, 0x18B0, 0x18F0, 0x1931, 0x1972, 0x19B3, 0x19F5, 0x1A36, 0x1A77, 0x1AB8, 0x1AFA, 0x1B3B, 0x1B7D, 0x1BBE, 0x1C00, 0x1C41, 0x1C83, 0x1CC5, 0x1D07,
    0x1D48, 0x1D8A, 0x1DCC, 0x1E0E, 0x1E51, 0x1E93, 0x1ED5, 0x1F17, 0x1F5A, 0x1F9C, 0x1FDF, 0x2021, 0x2064, 0x20A6, 0x20E9, 0x212C, 0x216F, 0x21B2, 0x21F5, 0x2238, 0x227B, 0x22BE, 0x2301, 0x2344,
    0x2388, 0x23CB, 0x240E, 0x2452, 0x2496, 0x24D9, 0x251D, 0x2561, 0x25A4, 0x25E8, 0x262C, 0x2670, 0x26B4, 0x26F8, 0x273D, 0x2781, 0x27C5, 0x280A, 0x284E, 0x2892, 0x28D7, 0x291C, 0x2960, 0x29A5,
    0x29EA, 0x2A2F, 0x2A74, 0x2AB9, 0x2AFE, 0x2B43, 0x2B88, 0x2BCD, 0x2C13, 0x2C58, 0x2C9D, 0x2CE3, 0x2D28, 0x2D6E, 0x2DB4, 0x2DF9, 0x2E3F, 0x2E85, 0x2ECB, 0x2F11, 0x2F57, 0x2F9D, 0x2FE3, 0x302A,
    0x3070, 0x30B6, 0x30FD, 0x3143, 0x318A, 0x31D0, 0x3217, 0x325E, 0x32A5, 0x32EC, 0x3332, 0x3379, 0x33C1, 0x3408, 0x344F, 0x3496, 0x34DD, 0x3525, 0x356C, 0x35B4, 0x35FB, 0x3643, 0x368B, 0x36D3,
    0x371A, 0x3762, 0x37AA, 0x37F2, 0x383A, 0x3883, 0x38CB, 0x3913, 0x395C, 0x39A4, 0x39ED, 0x3A35, 0x3A7E, 0x3AC6, 0x3B0F, 0x3B58, 0x3BA1, 0x3BEA, 0x3C33, 0x3C7C, 0x3CC5, 0x3D0E, 0x3D58, 0x3DA1,
    0x3DEA, 0x3E34, 0x3E7D, 0x3EC7, 0x3F11, 0x3F5A, 0x3FA4, 0x3FEE, 0x4038, 0x4082, 0x40CC, 0x4116, 0x4161, 0x41AB, 0x41F5, 0x4240, 0x428A, 0x42D5, 0x431F, 0x436A, 0x43B5, 0x4400, 0x444B, 0x4495,
    0x44E1, 0x452C, 0x4577, 0x45C2, 0x460D, 0x4659, 0x46A4, 0x46F0, 0x473B, 0x4787, 0x47D3, 0x481E, 0x486A, 0x48B6, 0x4902, 0x494E, 0x499A, 0x49E6, 0x4A33, 0x4A7F, 0x4ACB, 0x4B18, 0x4B64, 0x4BB1,
    0x4BFE, 0x4C4A, 0x4C97, 0x4CE4, 0x4D31, 0x4D7E, 0x4DCB, 0x4E18, 0x4E66, 0x4EB3, 0x4F00, 0x4F4E, 0x4F9B, 0x4FE9, 0x5036, 0x5084, 0x50D2, 0x5120, 0x516E, 0x51BC, 0x520A, 0x5258, 0x52A6, 0x52F4,
    0x5343, 0x5391, 0x53E0, 0x542E, 0x547D, 0x54CC, 0x551A, 0x5569, 0x55B8, 0x5607, 0x5656, 0x56A5, 0x56F4, 0x5744, 0x5793, 0x57E2, 0x5832, 0x5882, 0x58D1, 0x5921, 0x5971, 0x59C1, 0x5A10, 0x5A60,
    0x5AB0, 0x5B01, 0x5B51, 0x5BA1, 0x5BF1, 0x5C42, 0x5C92, 0x5CE3, 0x5D34, 0x5D84, 0x5DD5, 0x5E26, 0x5E77, 0x5EC8, 0x5F19, 0x5F6A, 0x5FBB, 0x600D, 0x605E, 0x60B0, 0x6101, 0x6153, 0x61A4, 0x61F6,
    0x6248, 0x629A, 0x62EC, 0x633E, 0x6390, 0x63E2, 0x6434, 0x6487, 0x64D9, 0x652C, 0x657E, 0x65D1, 0x6624, 0x6676, 0x66C9, 0x671C, 0x676F, 0x67C2, 0x6815, 0x6869, 0x68BC, 0x690F, 0x6963, 0x69B6,
    0x6A0A, 0x6A5E, 0x6AB1, 0x6B05, 0x6B59, 0x6BAD, 0x6C01, 0x6C55, 0x6CAA, 0x6CFE, 0x6D52, 0x6DA7, 0x6DFB, 0x6E50, 0x6EA4, 0x6EF9, 0x6F4E, 0x6FA3, 0x6FF8, 0x704D, 0x70A2, 0x70F7, 0x714D, 0x71A2,
    0x71F7, 0x724D, 0x72A2, 0x72F8, 0x734E, 0x73A4, 0x73FA, 0x7450, 0x74A6, 0x74FC, 0x7552, 0x75A8, 0x75FF, 0x7655, 0x76AC, 0x7702, 0x7759, 0x77B0, 0x7807, 0x785E, 0x78B4, 0x790C, 0x7963, 0x79BA,
    0x7A11, 0x7A69, 0x7AC0, 0x7B18, 0x7B6F, 0x7BC7, 0x7C1F, 0x7C77, 0x7CCF, 0x7D27, 0x7D7F, 0x7DD7, 0x7E2F, 0x7E88, 0x7EE0, 0x7F38, 0x7F91, 0x7FEA, 0x8042, 0x809B, 0x80F4, 0x814D, 0x81A6, 0x81FF,
    0x8259, 0x82B2, 0x830B, 0x8365, 0x83BE, 0x8418, 0x8472, 0x84CB, 0x8525, 0x857F, 0x85D9, 0x8633, 0x868E, 0x86E8, 0x8742, 0x879D, 0x87F7, 0x8852, 0x88AC, 0x8907, 0x8962, 0x89BD, 0x8A18, 0x8A73,
    0x8ACE, 0x8B2A, 0x8B85, 0x8BE0, 0x8C3C, 0x8C97, 0x8CF3, 0x8D4F, 0x8DAB, 0x8E07, 0x8E63, 0x8EBF, 0x8F1B, 0x8F77, 0x8FD4, 0x9030, 0x908C, 0x90E9, 0x9146, 0x91A2, 0x91FF, 0x925C, 0x92B9, 0x9316,
    0x9373, 0x93D1, 0x942E, 0x948C, 0x94E9, 0x9547, 0x95A4, 0x9602, 0x9660, 0x96BE, 0x971C, 0x977A, 0x97D8, 0x9836, 0x9895, 0x98F3, 0x9952, 0x99B0, 0x9A0F, 0x9A6E, 0x9ACD, 0x9B2C, 0x9B8B, 0x9BEA,
    0x9C49, 0x9CA8, 0x9D08, 0x9D67, 0x9DC7, 0x9E26, 0x9E86, 0x9EE6, 0x9F46, 0x9FA6, 0xA006, 0xA066, 0xA0C6, 0xA127, 0xA187, 0xA1E8, 0xA248, 0xA2A9, 0xA30A, 0xA36B, 0xA3CC, 0xA42D, 0xA48E, 0xA4EF,
    0xA550, 0xA5B2, 0xA613, 0xA675, 0xA6D6, 0xA738, 0xA79A, 0xA7FC, 0xA85E, 0xA8C0, 0xA922, 0xA984, 0xA9E7, 0xAA49, 0xAAAC, 0xAB0E, 0xAB71, 0xABD4, 0xAC37, 0xAC9A, 0xACFD, 0xAD60, 0xADC3, 0xAE27,
    0xAE8A, 0xAEED, 0xAF51, 0xAFB5, 0xB019, 0xB07C, 0xB0E0, 0xB145, 0xB1A9, 0xB20D, 0xB271, 0xB2D6, 0xB33A, 0xB39F, 0xB403, 0xB468, 0xB4CD, 0xB532, 0xB597, 0xB5FC, 0xB662, 0xB6C7, 0xB72C, 0xB792,
    0xB7F7, 0xB85D, 0xB8C3, 0xB929, 0xB98F, 0xB9F5, 0xBA5B, 0xBAC1, 0xBB28, 0xBB8E, 0xBBF5, 0xBC5B, 0xBCC2, 0xBD29, 0xBD90, 0xBDF7, 0xBE5E, 0xBEC5, 0xBF2C, 0xBF94, 0xBFFB, 0xC063, 0xC0CA, 0xC132,
    0xC19A, 0xC202, 0xC26A, 0xC2D2, 0xC33A, 0xC3A2, 0xC40B, 0xC473, 0xC4DC, 0xC544, 0xC5AD, 0xC616, 0xC67F, 0xC6E8, 0xC751, 0xC7BB, 0xC824, 0xC88D, 0xC8F7, 0xC960, 0xC9CA, 0xCA34, 0xCA9E, 0xCB08,
    0xCB72, 0xCBDC, 0xCC47, 0xCCB1, 0xCD1B, 0xCD86, 0xCDF1, 0xCE5B, 0xCEC6, 0xCF31, 0xCF9C, 0xD008, 0xD073, 0xD0DE, 0xD14A, 0xD1B5, 0xD221, 0xD28D, 0xD2F8, 0xD364, 0xD3D0, 0xD43D, 0xD4A9, 0xD515,
    0xD582, 0xD5EE, 0xD65B, 0xD6C7, 0xD734, 0xD7A1, 0xD80E, 0xD87B, 0xD8E9, 0xD956, 0xD9C3, 0xDA31, 0xDA9E, 0xDB0C, 0xDB7A, 0xDBE8, 0xDC56, 0xDCC4, 0xDD32, 0xDDA0, 0xDE0F, 0xDE7D, 0xDEEC, 0xDF5B,
    0xDFC9, 0xE038, 0xE0A7, 0xE116, 0xE186, 0xE1F5, 0xE264, 0xE2D4, 0xE343, 0xE3B3, 0xE423, 0xE493, 0xE503, 0xE573, 0xE5E3, 0xE654, 0xE6C4, 0xE735, 0xE7A5, 0xE816, 0xE887, 0xE8F8, 0xE969, 0xE9DA,
    0xEA4B, 0xEABC, 0xEB2E, 0xEB9F, 0xEC11, 0xEC83, 0xECF5, 0xED66, 0xEDD9, 0xEE4B, 0xEEBD, 0xEF2F, 0xEFA2, 0xF014, 0xF087, 0xF0FA, 0xF16D, 0xF1E0, 0xF253, 0xF2C6, 0xF339, 0xF3AD, 0xF420, 0xF494,
    0xF507, 0xF57B, 0xF5EF, 0xF663, 0xF6D7, 0xF74C, 0xF7C0, 0xF834, 0xF8A9, 0xF91E, 0xF992, 0xFA07, 0xFA7C, 0xFAF1, 0xFB66, 0xFBDC, 0xFC51, 0xFCC7, 0xFD3C, 0xFDB2, 0xFE28, 0xFE9E, 0xFF14, 0xFF8A,
};

static constexpr u8 kVolumeTable[724] = {
    0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02,
    0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x02, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03,
    0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x03, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04,
    0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x05, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06, 0x06,
    0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x07, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x08, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09, 0x09,
    0x09, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0A, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0B, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0D, 0x0E,
    0x0E, 0x0E, 0x0E, 0x0E, 0x0E, 0x0E, 0x0F, 0x0F, 0x0F, 0x0F, 0x0F, 0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x11, 0x11, 0x11, 0x11, 0x11, 0x12, 0x12, 0x12, 0x12, 0x12, 0x13, 0x13, 0x13, 0x13, 0x14,
    0x14, 0x14, 0x14, 0x14, 0x15, 0x15, 0x15, 0x15, 0x16, 0x16, 0x16, 0x16, 0x17, 0x17, 0x17, 0x18, 0x18, 0x18, 0x18, 0x19, 0x19, 0x19, 0x19, 0x1A, 0x1A, 0x1A, 0x1B, 0x1B, 0x1B, 0x1C, 0x1C, 0x1C,
    0x1D, 0x1D, 0x1D, 0x1E, 0x1E, 0x1E, 0x1F, 0x1F, 0x1F, 0x20, 0x20, 0x20, 0x21, 0x21, 0x22, 0x22, 0x22, 0x23, 0x23, 0x24, 0x24, 0x24, 0x25, 0x25, 0x26, 0x26, 0x27, 0x27, 0x27, 0x28, 0x28, 0x29,
    0x29, 0x2A, 0x2A, 0x2B, 0x2B, 0x2C, 0x2C, 0x2D, 0x2D, 0x2E, 0x2E, 0x2F, 0x2F, 0x30, 0x31, 0x31, 0x32, 0x32, 0x33, 0x33, 0x34, 0x35, 0x35, 0x36, 0x36, 0x37, 0x38, 0x38, 0x39, 0x3A, 0x3A, 0x3B,
    0x3C, 0x3C, 0x3D, 0x3E, 0x3F, 0x3F, 0x40, 0x41, 0x42, 0x42, 0x43, 0x44, 0x45, 0x45, 0x46, 0x47, 0x48, 0x49, 0x4A, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x51, 0x52, 0x52, 0x53, 0x54, 0x55,
    0x56, 0x57, 0x58, 0x59, 0x5A, 0x5B, 0x5D, 0x5E, 0x5F, 0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x67, 0x68, 0x69, 0x6A, 0x6B, 0x6D, 0x6E, 0x6F, 0x71, 0x72, 0x73, 0x75, 0x76, 0x77, 0x79, 0x7A, 0x7B,
    0x7D, 0x7E, 0x7F, 0x20, 0x21, 0x21, 0x21, 0x22, 0x22, 0x23, 0x23, 0x23, 0x24, 0x24, 0x25, 0x25, 0x26, 0x26, 0x26, 0x27, 0x27, 0x28, 0x28, 0x29, 0x29, 0x2A, 0x2A, 0x2B, 0x2B, 0x2C, 0x2C, 0x2D,
    0x2D, 0x2E, 0x2E, 0x2F, 0x2F, 0x30, 0x30, 0x31, 0x31, 0x32, 0x33, 0x33, 0x34, 0x34, 0x35, 0x36, 0x36, 0x37, 0x37, 0x38, 0x39, 0x39, 0x3A, 0x3B, 0x3B, 0x3C, 0x3D, 0x3E, 0x3E, 0x3F, 0x40, 0x40,
    0x41, 0x42, 0x43, 0x43, 0x44, 0x45, 0x46, 0x47, 0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4D, 0x4E, 0x4F, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D,
    0x5E, 0x5F, 0x60, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x69, 0x6A, 0x6B, 0x6C, 0x6D, 0x6F, 0x70, 0x71, 0x73, 0x74, 0x75, 0x77, 0x78, 0x79, 0x7B, 0x7C, 0x7E, 0x7E, 0x40, 0x41, 0x42, 0x43, 0x43,
    0x44, 0x45, 0x46, 0x47, 0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F, 0x60, 0x61,
    0x62, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6B, 0x6C, 0x6D, 0x6E, 0x70, 0x71, 0x72, 0x74, 0x75, 0x76, 0x78, 0x79, 0x7B, 0x7C, 0x7D, 0x7E, 0x40, 0x41, 0x42, 0x42, 0x43, 0x44, 0x45, 0x46, 0x46,
    0x47, 0x48, 0x49, 0x4A, 0x4B, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F, 0x50, 0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59, 0x5A, 0x5B, 0x5C, 0x5D, 0x5E, 0x5F, 0x60, 0x61, 0x62, 0x63, 0x65, 0x66,
    0x67, 0x68, 0x69, 0x6A, 0x6C, 0x6D, 0x6E, 0x6F, 0x71, 0x72, 0x73, 0x75, 0x76, 0x77, 0x79, 0x7A, 0x7C, 0x7D, 0x7E, 0x7F,
};

enum SndCmd : u8
{
    StartSeq = 0,
    StopSeq = 1,
    PrepareSeq = 2,
    StartPreparedSeq = 3,
    PauseSeq = 4,
    SkipSeq = 5,
    PlayerParam = 6,
    TrackParam = 7,
    MuteTrack = 8,
    AllocatableChannel = 9,
    PlayerLocalVar = 10,
    PlayerGlobalVar = 11,
    StartTimer = 12,
    StopTimer = 13,
    SetupChannelPcm = 14,
    SetupChanelPsg = 15,
    SetupChannelNoise = 16,
    SetupCapture = 17,
    SetupAlarm = 18,
    ChannelTimer = 19,
    ChannelVolume = 20,
    ChannelPan = 21,
    SurroundDecay = 22,
    MasterVolume = 23,
    MasterPan = 24,
    OutputSelector = 25,
    LockChannel = 26,
    UnlockChannel = 27,
    StopUnlockedChannel = 28,
    SetSharedWork = 29,
    InvalidateSeq = 30,
    InvalidateBank = 31,
    InvalidateWave = 32,
    ReadDriverInfo = 33,
};

ARM7HLE::ARM7HLE(NDS& nds) : NDSHost(nds)
{
    if (NDSHost.ConsoleType == 0)
    {
        NDSHost.RegisterEventFuncs(Event_SoundCmdHle, this, { MakeEventThunk(ARM7HLE, OnSoundCmdEvent) });
        NDSHost.RegisterEventFuncs(Event_SoundAlarmHle, this, { MakeEventThunk(ARM7HLE, OnSoundAlarmEvent) });
        NDSHost.RegisterEventFuncs(Event_WifiScanHle, this, { MakeEventThunk(ARM7HLE, OnWifiScanEvent) });
        NDSHost.RegisterEventFuncs(Event_MicSampleHle, this, { MakeEventThunk(ARM7HLE, OnMicSampleEvent) });
    }
}

ARM7HLE::~ARM7HLE()
{
    if (NDSHost.ConsoleType == 0)
    {
        NDSHost.UnregisterEventFuncs(Event_SoundCmdHle);
        NDSHost.UnregisterEventFuncs(Event_SoundAlarmHle);
        NDSHost.UnregisterEventFuncs(Event_WifiScanHle);
        NDSHost.UnregisterEventFuncs(Event_MicSampleHle);
    }
}

void ARM7HLE::NitroTrack::Init()
{
    noteBuffer = 0;
    curNoteAddr = 0;
    statusFlags = TRK_ACTIVE | TRK_NOTE_WAIT | TRK_CMP;
    loopLevel = 0;
    instrIndex = 0;
    priority = 64;
    volume = 127;
    expression = 127;
    trackUnk0a = 0;
    pan = 0;
    trackUnk09 = 0;
    pitchBend = 0;
    frequency = 0;
    attackRate = 255;
    decayRate = 255;
    sustainRate = 255;
    releaseRate = 255;
    trackUnk01 = 127;
    pitchBendRange = 2;
    trackUnk14 = 60;
    portamentoTime = 0;
    sweepPitch = 0;
    transpose = 0;
    channelMask = 0xFFFF;
    modType = 0;
    modDepth = 0;
    modRange = 1;
    modSpeed = 16;
    modDelay = 0;
    restCounter = 0;
    chanList = -1;
}

void ARM7HLE::Reset()
{
    FirmwareData.fill(0);
    TsStatus = 0;
    TsData.fill(0);
    TsNumSamples = 0;
    TsSamplePos.fill(0);
    PmData.fill(0);
    CartCmd = 0;
    CartDataPos = 0;
    CartBuffer = 0;
    MicData.fill(0);
    MicSampleFlags = 0;
    MicSampleBuf = 0;
    MicSampleSize = 0;
    MicSampleMaxCount = 0;
    MicSampleCount = 0;
    WmMsgPtr = 0;
    WmStatusPtr = 0;
    WmFifo7to9Ptr = 0;
    WmScanChannel = 0;

    SndEngine = -1;
    SndCmdQueue.clear();
    SndSharedMem = 0;
    SndCounter = 0;
    SndCmdOffset = 0xFFFFFFFFu;
    SndCmdTranslate = false;
    for (int i = 0; i < 16; i++)
    {
        SndChannels[i] = NitroChannel{};
        SndChannels[i].id = (u8)i;
        SndSequences[i] = NitroSequence{};
        SndSequences[i].id = (u8)i;
    }
    for (auto& t : SndTracks) t = NitroTrack{};
    for (auto& a : SndAlarms) a = NitroAlarm{};
    SndChanVol.fill(0);
    SndChanPan.fill(0);
    SndMasterPan = -1;
    SndSurroundDecay = 0;
    SndLockedMask = 0;
    SndWeakLockedMask = 0;

    if (NDSHost.ConsoleType == 0)
    {
        NDSHost.CancelEvent(Event_SoundCmdHle);
        NDSHost.CancelEvent(Event_SoundAlarmHle);
        NDSHost.CancelEvent(Event_WifiScanHle);
        NDSHost.CancelEvent(Event_MicSampleHle);
    }

    if (NDSHost.HLE7Enabled)
    {
        NDSHost.IPCFIFOCnt7 = 0x8000;
        MacAddress mac = DEFAULT_MAC;
        if (auto* fwMem = NDSHost.SPI.GetFirmwareMem())
        {
            const MacAddress& fwMac = fwMem->GetFirmware().GetHeader().MacAddr;
            if ((fwMac[0] | fwMac[1] | fwMac[2] | fwMac[3] | fwMac[4] | fwMac[5]) != 0)
                mac = fwMac;
        }
        for (u32 i = 0; i < 6; i++)
            Write8(0x027FFCF4u + i, mac[i]);
        Write16(0x027FFCFA, 0x2082);
    }
}

void ARM7HLE::DoSavestate(Savestate* file)
{
    file->Section("A7HL");
    file->VarArray(FirmwareData.data(), sizeof(FirmwareData));
    file->Var32((u32*)&TsStatus);
    file->VarArray(TsData.data(), sizeof(TsData));
    file->Var16(&TsNumSamples);
    file->VarArray(TsSamplePos.data(), sizeof(TsSamplePos));
    file->VarArray(PmData.data(), sizeof(PmData));
    file->Var32(&CartCmd);
    file->Var32(&CartDataPos);
    file->Var32(&CartBuffer);
    file->VarArray(MicData.data(), sizeof(MicData));
    file->Var8(&MicSampleFlags);
    file->Var32(&MicSampleBuf);
    file->Var32(&MicSampleSize);
    file->Var32(&MicSampleMaxCount);
    file->Var32(&MicSampleCount);
    file->Var32(&WmMsgPtr);
    file->Var32(&WmStatusPtr);
    file->Var32(&WmFifo7to9Ptr);
    file->Var16(&WmScanChannel);

    file->Var8((u8*)&SndEngine);
    file->Var32(&SndCounter);
    file->Var32(&SndSharedMem);
    file->Var16(&SndLockedMask);
    file->Var16(&SndWeakLockedMask);
    file->Var32(&SndCmdOffset);
    file->Bool32(&SndCmdTranslate);
    file->Var32((u32*)&SndMasterPan);
    file->Var32((u32*)&SndSurroundDecay);
    file->VarArray(SndChanVol.data(), sizeof(SndChanVol));
    file->VarArray(SndChanPan.data(), sizeof(SndChanPan));
    file->VarArray(SndChannels.data(), sizeof(SndChannels));
    file->VarArray(SndSequences.data(), sizeof(SndSequences));
    file->VarArray(SndTracks.data(), sizeof(SndTracks));
    file->VarArray(SndAlarms.data(), sizeof(SndAlarms));

    u32 qsize = file->Saving ? (u32)SndCmdQueue.size() : 0;
    file->Var32(&qsize);
    if (!file->Saving)
    {
        SndCmdQueue.clear();
        if (qsize > 4096) qsize = 4096;
    }
    for (u32 i = 0; i < qsize; i++)
    {
        u32 val = file->Saving ? SndCmdQueue[i] : 0;
        file->Var32(&val);
        if (!file->Saving) SndCmdQueue.push_back(val);
    }
}

u8 ARM7HLE::Read8(u32 addr) const
{
    if ((addr & 0xFF000000u) == 0x02000000u)
        return NDSHost.MainRAM[addr & NDSHost.MainRAMMask];
    return NDSHost.ARM7Read8(addr);
}

u16 ARM7HLE::Read16(u32 addr) const
{
    if ((addr & 0xFF000000u) == 0x02000000u)
        return *(const u16*)&NDSHost.MainRAM[addr & NDSHost.MainRAMMask & ~1u];
    return NDSHost.ARM7Read16(addr);
}

u32 ARM7HLE::Read32(u32 addr) const
{
    if ((addr & 0xFF000000u) == 0x02000000u)
        return *(const u32*)&NDSHost.MainRAM[addr & NDSHost.MainRAMMask & ~3u];
    return NDSHost.ARM7Read32(addr);
}

void ARM7HLE::Write8(u32 addr, u8 val)
{
    if ((addr & 0xFF000000u) == 0x02000000u)
    {
        NDSHost.MainRAM[addr & NDSHost.MainRAMMask] = val;
        rc_mark_ram_write(nullptr, addr);
        return;
    }
    NDSHost.ARM7Write8(addr, val);
}

void ARM7HLE::Write16(u32 addr, u16 val)
{
    if ((addr & 0xFF000000u) == 0x02000000u)
    {
        *(u16*)&NDSHost.MainRAM[addr & NDSHost.MainRAMMask & ~1u] = val;
        rc_mark_ram_write(nullptr, addr);
        return;
    }
    NDSHost.ARM7Write16(addr, val);
}

void ARM7HLE::Write32(u32 addr, u32 val)
{
    if ((addr & 0xFF000000u) == 0x02000000u)
    {
        *(u32*)&NDSHost.MainRAM[addr & NDSHost.MainRAMMask & ~3u] = val;
        rc_mark_ram_write(nullptr, addr);
        return;
    }
    NDSHost.ARM7Write32(addr, val);
}

void ARM7HLE::SendIPCSync(u8 val)
{
    NDSHost.IPCSync9 = (NDSHost.IPCSync9 & 0xFFF0u) | (val & 0x0Fu);
}

void ARM7HLE::SendIPCFifo(IpcFifoTag tag, u32 data, bool err)
{
    const u32 msg = ((u32)tag & 0x1Fu) | ((err ? 1u : 0u) << 5) | ((data & 0x03FFFFFFu) << 6);
    if (NDSHost.IPCFIFO7.IsFull())
    {
        NDSHost.IPCFIFOCnt7 |= 0x4000;
        return;
    }
    const bool wasEmpty = NDSHost.IPCFIFO7.IsEmpty();
    if (NDSHost.IPCRecvHook) NDSHost.IPCRecvHook(NDSHost.IPCSendUser, msg);
    NDSHost.IPCFIFO7.Write(msg);
    if (wasEmpty && (NDSHost.IPCFIFOCnt9 & 0x0400))
        NDSHost.SetIRQ(0, IRQ_IPCRecv);
}

void ARM7HLE::OnIPCSync()
{
    const u8 dataIn = (u8)(NDSHost.IPCSync7 & 0x0Fu);
    if (dataIn < 5)
    {
        SendIPCSync(dataIn + 1);
    }
    else if (dataIn == 5)
    {
        SendIPCSync(0);
        Write32(0x027FFF8C, 0x3FFF0u);
    }
}

void ARM7HLE::OnIPCRecv()
{
    while (!NDSHost.IPCFIFO9.IsEmpty())
    {
        const u32 val = NDSHost.IPCFIFO9.Read();
        if (NDSHost.IPCFIFO9.IsEmpty() && (NDSHost.IPCFIFOCnt9 & 0x0004))
            NDSHost.SetIRQ(0, IRQ_IPCSendDone);

        const auto tag = (IpcFifoTag)(val & 0x1Fu);
        const bool err = ((val >> 5) & 1u) != 0;
        const u32 data = val >> 6;

        switch (tag)
        {
        case IpcFifoTag::Nvram:
            if (!err) FirmwareIPCRecv(data);
            break;
        case IpcFifoTag::Rtc:
            if (!err) RtcIPCRecv(data);
            break;
        case IpcFifoTag::Touchpanel:
            if (!err) TsIPCRecv(data);
            break;
        case IpcFifoTag::Sound:
            SoundIPCRecv(data);
            break;
        case IpcFifoTag::PowerManager:
            if (!err) PmIPCRecv(data);
            break;
        case IpcFifoTag::Mic:
            if (!err) MicIPCRecv(data);
            break;
        case IpcFifoTag::WirelessManager:
            if (!err) WmIPCRecv(data);
            break;
        case IpcFifoTag::Filesystem:
            if (err) CartIPCRecv(data);
            break;
        case IpcFifoTag::Os:
            if (data == 0x1000) SendIPCFifo(IpcFifoTag::Os, 0x1000, false);
            break;
        case IpcFifoTag::Cartridge:
            if ((data & 0x3F) == 1) SendIPCFifo(IpcFifoTag::Cartridge, 0x1, false);
            break;
        case IpcFifoTag::ControlDrivingWirelessLib:
            SendIPCFifo(IpcFifoTag::ControlDrivingWirelessLib, data, false);
            break;
        default:
            break;
        }
    }
}

void ARM7HLE::OnScanline(u16 vcount)
{
    if (!TsNumSamples) return;
    for (u16 i = 0; i < TsNumSamples && i < 4; i++)
    {
        if (vcount == TsSamplePos[i])
        {
            TsSample();
            SendIPCFifo(IpcFifoTag::Touchpanel, 0x03009000u | i, false);
            break;
        }
    }
}

void ARM7HLE::OnFrame()
{
    const u32 extKey = (NDSHost.KeyInput >> 16) & 0xFFFFu;
    Write16(0x027FFFA8, (u16)((extKey << 10) & 0x2C00u));
    const u32 frameCounter = Read32(0x027FFC3C);
    Write32(0x027FFC3C, frameCounter + 1);
}

void ARM7HLE::FirmwareIPCRecv(u32 data)
{
    if (data & (1u << 25)) FirmwareData.fill(0);
    FirmwareData[(data >> 16) & 0xFu] = (u16)data;
    if (!(data & (1u << 24))) return;

    const u16 cmd = (u16)((FirmwareData[0] >> 8) - 0x20);
    switch (cmd)
    {
    case 0: SendIPCFifo(IpcFifoTag::Nvram, 0x0300A000, false); break;
    case 1: SendIPCFifo(IpcFifoTag::Nvram, 0x0300A100, false); break;
    case 2:
    {
        const u32 addr = (((u32)(FirmwareData[0] & 0xFF)) << 24) | ((u32)FirmwareData[1] << 8) | (((u32)FirmwareData[2] >> 8) & 0xFF);
        if (addr >= 0x02000000u && addr < 0x02800000u)
        {
            // NVRAM RDSR: WIP=0 (not busy), WEL=1 (write-enable latch set)
            Write8(addr, 0x02);
            SendIPCFifo(IpcFifoTag::Nvram, 0x0300A200, false);
        }
        else
            SendIPCFifo(IpcFifoTag::Nvram, 0x0300A202, false);
        break;
    }
    case 3:
    {
        const u32 addr = ((u32)FirmwareData[4] << 16) | FirmwareData[5];
        if (addr >= 0x02000000u && addr < 0x02800000u)
        {
            const u32 src = (((u32)(FirmwareData[0] & 0xFF)) << 16) | FirmwareData[1];
            const u32 len = ((u32)FirmwareData[2] << 16) | FirmwareData[3];
            const auto& fw = NDSHost.SPI.GetFirmwareMem()->GetFirmware();
            const u8* buf = fw.Buffer();
            const u32 fwLen = fw.Length();
            if (buf && fwLen > 0)
            {
                for (u32 i = 0; i < len; i++)
                    Write8(addr + i, buf[(src + i) % fwLen]);
            }
            SendIPCFifo(IpcFifoTag::Nvram, 0x0300A300, false);
        }
        else
            SendIPCFifo(IpcFifoTag::Nvram, 0x0300A302, false);
        break;
    }
    case 5:
    {
        const u32 srcAddr = ((u32)FirmwareData[3] << 16) | FirmwareData[4];
        if (srcAddr >= 0x02000000u && srcAddr < 0x02800000u)
        {
            const u32 dst = (((u32)(FirmwareData[0] & 0xFF)) << 16) | FirmwareData[1];
            const u32 len = FirmwareData[2];
            auto& fw = NDSHost.SPI.GetFirmwareMem()->GetFirmware();
            u8* buf = fw.Buffer();
            const u32 fwLen = fw.Length();
            if (buf && fwLen > 0)
            {
                for (u32 i = 0; i < len; i++)
                    buf[(dst + i) % fwLen] = Read8(srcAddr + i);
            }
            SendIPCFifo(IpcFifoTag::Nvram, 0x0300A500, false);
        }
        else
            SendIPCFifo(IpcFifoTag::Nvram, 0x0300A502, false);
        break;
    }
    default: break;
    }
}

void ARM7HLE::RtcIPCRecv(u32 data)
{
    const u32 cmd = (data >> 8) & 0x7Fu;
    if ((cmd >= 2 && cmd <= 15) || (cmd >= 26 && cmd <= 34) || cmd >= 42)
    {
        SendIPCFifo(IpcFifoTag::Rtc, 0x8001u | (cmd << 8), false);
        return;
    }
    const u8* dt = NDSHost.RTC.RawDateTime();
    switch (cmd)
    {
    case 0x10:
        for (u32 i = 0; i < 7; i++) Write8(0x027FFDE8 + i, dt[i]);
        SendIPCFifo(IpcFifoTag::Rtc, 0x9000, false);
        break;
    case 0x11:
        for (u32 i = 0; i < 4; i++) Write8(0x027FFDE8 + i, dt[i]);
        SendIPCFifo(IpcFifoTag::Rtc, 0x9100, false);
        break;
    case 0x12:
        for (u32 i = 4; i < 7; i++) Write8(0x027FFDE8 + i, dt[i]);
        SendIPCFifo(IpcFifoTag::Rtc, 0x9200, false);
        break;
    default: break;
    }
}

void ARM7HLE::TsSample()
{
    u32 ts = (u32)Read16(0x027FFFAA) | ((u32)Read16(0x027FFFAC) << 16);
    const bool isPressed = (NDSHost.KeyInput & (1u << 22)) == 0;
    if (isPressed)
    {
        const TSC* tsc = NDSHost.SPI.GetTSC();
        const u32 x = tsc ? (tsc->GetRawTouchX() & 0xFFFu) : 0u;
        const u32 y = tsc ? (tsc->GetRawTouchY() & 0xFFFu) : 0u;
        ts &= 0xF9000000u;
        ts |= x;
        ts |= y << 12;
        ts |= 0x01000000u;
    }
    else
    {
        ts &= 0xFE000000u;
        ts |= 0x06000000u;
    }
    Write16(0x027FFFAA, (u16)(ts & 0xFFFFu));
    Write16(0x027FFFAC, (u16)(ts >> 16));
}

void ARM7HLE::TsIPCRecv(u32 data)
{
    if (data & (1u << 25)) TsData.fill(0);
    TsData[(data >> 16) & 0xFu] = (u16)data;
    if (!(data & (1u << 24))) return;

    switch (TsData[0] >> 8)
    {
    case 0:
        TsSample();
        SendIPCFifo(IpcFifoTag::Touchpanel, 0x03008000, false);
        break;
    case 1:
    {
        if (TsStatus != 0) { SendIPCFifo(IpcFifoTag::Touchpanel, 0x03008103, false); return; }
        const u16 num = TsData[0] & 0xFFu;
        if (num == 0 || num > 4) { SendIPCFifo(IpcFifoTag::Touchpanel, 0x03008102, false); return; }
        const u16 offset = TsData[1];
        if (offset >= 263) { SendIPCFifo(IpcFifoTag::Touchpanel, 0x03008102, false); return; }
        TsNumSamples = num;
        for (u16 i = 0; i < num; i++)
            TsSamplePos[i] = (u16)((offset + ((i * 263u / num) % 263u)) % 263u);
        TsStatus = 2;
        SendIPCFifo(IpcFifoTag::Touchpanel, 0x03008100, false);
        break;
    }
    case 2:
        if (TsStatus != 2) { SendIPCFifo(IpcFifoTag::Touchpanel, 0x03008203, false); return; }
        TsNumSamples = 0;
        TsStatus = 0;
        SendIPCFifo(IpcFifoTag::Touchpanel, 0x03008200, false);
        break;
    case 3:
        TsSample();
        SendIPCFifo(IpcFifoTag::Touchpanel, 0x03008300, false);
        break;
    default: break;
    }
}

void ARM7HLE::PmIPCRecv(u32 data)
{
    if (data & 0x02000000u) PmData.fill(0);
    PmData[(data >> 16) & 0xFu] = (u16)data;
    if (!(data & 0x01000000u)) return;

    const u16 cmd = (u16)((PmData[0] >> 8) - 0x60);
    switch (cmd)
    {
    case 1: SendIPCFifo(IpcFifoTag::PowerManager, 0x0300E300, false); break;
    case 3: SendIPCFifo(IpcFifoTag::PowerManager, 0x0300E300, false); break;
    case 4: SendIPCFifo(IpcFifoTag::PowerManager, 0x0300E400, false); break;
    default:
        SendIPCFifo(IpcFifoTag::PowerManager, 0x03008000u | (((PmData[1] + 0x70u) & 0xFFu) << 8), false);
        break;
    }
}

void ARM7HLE::CartIPCRecv(u32 data)
{
    if (CartDataPos == 0) CartCmd = data;

    switch (CartCmd)
    {
    case 0:
        if (CartDataPos == 1)
        {
            CartBuffer = data;
            SendIPCFifo(IpcFifoTag::Filesystem, 0x1, true);
            CartDataPos = 0;
            return;
        }
        break;
    case 2:
        SendIPCFifo(IpcFifoTag::Filesystem, 0x1, true);
        CartDataPos = 0;
        return;
    case 6:
    {
        const u32 offset = Read32(CartBuffer + 0x0C);
        const u32 dst = Read32(CartBuffer + 0x10);
        const u32 len = Read32(CartBuffer + 0x14);
        const u8* sram = NDSHost.NDSCartSlot.GetSaveMemory();
        const u32 sramLen = NDSHost.NDSCartSlot.GetSaveMemoryLength();
        for (u32 i = 0; i < len;)
        {
            const u32 addr = dst + i;
            const u32 cartOff = sramLen ? (offset + i) % sramLen : 0;
            if ((addr >> 24) == 2 && !rc_ram_page_active[(addr >> 12) & 0x7FF])
            {
                // An active page needs per-address code invalidation. Other pages
                // are ordinary RAM and the byte writer has no further side effects.
                u32 n = std::min(len - i, 0x1000u - (addr & 0xFFFu));
                u8* out = NDSHost.MainRAM + (addr & NDSHost.MainRAMMask);
                if (sram && sramLen)
                {
                    n = std::min(n, sramLen - cartOff);
                    if (offset + i != 0) n = std::min(n, 0u - (offset + i));
                    memcpy(out, sram + cartOff, n);
                }
                else memset(out, 0xFF, n);
                i += n;
            }
            else
            {
                Write8(addr, sram && sramLen ? sram[cartOff] : 0xFF);
                ++i;
            }
        }
        SendIPCFifo(IpcFifoTag::Filesystem, 0x1, true);
        CartDataPos = 0;
        return;
    }
    case 7:
    case 8:
    {
        const u32 src = Read32(CartBuffer + 0x0C);
        const u32 offset = Read32(CartBuffer + 0x10);
        const u32 len = Read32(CartBuffer + 0x14);
        u8* sram = NDSHost.NDSCartSlot.GetSaveMemory();
        const u32 sramLen = NDSHost.NDSCartSlot.GetSaveMemoryLength();
        if (sram && sramLen > 0 && len > 0)
        {
            const u32 mask = (sramLen & (sramLen - 1)) == 0 ? (sramLen - 1) : 0;
            const u32 startOff = mask ? (offset & mask) : (offset % sramLen);
            for (u32 i = 0; i < len;)
            {
                const u32 addr = src + i;
                const u32 cartAddr = offset + i;
                const u32 cartOff = mask ? (cartAddr & mask) : (cartAddr % sramLen);
                if ((addr >> 24) == 2)
                {
                    u32 n = std::min({len - i, 0x1000u - (addr & 0xFFFu), sramLen - cartOff});
                    if (cartAddr != 0) n = std::min(n, 0u - cartAddr);
                    memcpy(sram + cartOff, NDSHost.MainRAM + (addr & NDSHost.MainRAMMask), n);
                    i += n;
                }
                else
                {
                    sram[cartOff] = Read8(addr);
                    ++i;
                }
            }
            if (len > sramLen - startOff || offset > UINT32_MAX - (len - 1))
                Platform::WriteNDSSave(sram, sramLen, 0, sramLen, NDSHost.UserData);
            else
                Platform::WriteNDSSave(sram, sramLen, startOff, len, NDSHost.UserData);
        }
        SendIPCFifo(IpcFifoTag::Filesystem, 0x1, true);
        CartDataPos = 0;
        return;
    }
    case 9:
        SendIPCFifo(IpcFifoTag::Filesystem, 0x1, true);
        CartDataPos = 0;
        return;
    default:
        SendIPCFifo(IpcFifoTag::Filesystem, 0x1, true);
        CartDataPos = 0;
        return;
    }

    CartDataPos++;
}

void ARM7HLE::MicIPCRecv(u32 data)
{
    if (data & (1u << 25)) MicData.fill(0);
    MicData[(data >> 16) & 0xFu] = (u16)data;
    if (!(data & (1u << 24))) return;

    const u16 cmd = MicData[0] >> 8;
    switch (cmd)
    {
    case 0x40:
    {
        const u8 flags = (u8)(MicData[0] & 0x3u);
        s16 s = NDSHost.Mic.ReadSample();
        u16 out = (flags & 1) ? ((flags & 2) ? (u16)s : (u16)((s32)s + 0x8000))
                              : ((flags & 2) ? (u16)(s >> 8) : (u16)(((s >> 8) + 0x80) & 0xFF));
        if (flags & 1) Write16(0x027FFF94, out);
        else Write8(0x027FFF94, (u8)out);
        SendIPCFifo(IpcFifoTag::Mic, 0x300C000, false);
        break;
    }
    case 0x41:
    {
        MicSampleFlags = (u8)(MicData[0] & 0xFFu);
        MicSampleBuf = ((u32)MicData[1] << 16) | MicData[2];
        const u32 size = ((u32)MicData[3] << 16) | MicData[4];
        MicSampleSize = size >> (MicSampleFlags & 1u);
        MicSampleCount = 0;
        const u32 div = ((u32)MicData[5] << 16) | MicData[6];
        const u32 rate = div ? (33513982u / div) : 8000u;
        MicSampleMaxCount = (u32)((u64)MicSampleSize * 47605u / std::max(1u, rate));
        Write32(0x027FFF90, 0);
        NDSHost.ScheduleEvent(Event_MicSampleHle, false, 704, 0, 0);
        SendIPCFifo(IpcFifoTag::Mic, 0x300C100, false);
        break;
    }
    case 0x42:
        MicSampleSize = 0;
        NDSHost.CancelEvent(Event_MicSampleHle);
        SendIPCFifo(IpcFifoTag::Mic, 0x300C200, false);
        break;
    case 0x43:
    {
        const u32 div = ((u32)MicData[1] << 16) | MicData[2];
        const u32 rate = div ? (33513982u / div) : 8000u;
        MicSampleCount = 0;
        MicSampleMaxCount = (u32)((u64)MicSampleSize * 47605u / std::max(1u, rate));
        SendIPCFifo(IpcFifoTag::Mic, 0x300C300, false);
        break;
    }
    default: break;
    }
}

void ARM7HLE::OnMicSampleEvent(u32)
{
    if (MicSampleSize == 0 || MicSampleMaxCount == 0) return;
    const s16 raw = NDSHost.Mic.ReadSample();
    const bool is16 = (MicSampleFlags & 1u) != 0;
    const bool sign = (MicSampleFlags & 2u) != 0;
    u16 adj = is16 ? (sign ? (u16)raw : (u16)((s32)raw + 0x8000))
                   : (sign ? (u16)(raw >> 8) : (u16)(((raw >> 8) + 0x80) & 0xFF));
    const u32 addr = MicSampleBuf + ((u32)((u64)MicSampleCount * MicSampleSize / MicSampleMaxCount) << (u32)is16);
    if (is16) { Write16(addr, adj); Write16(0x027FFF94, adj); }
    else      { Write8(addr, (u8)adj); Write8(0x027FFF94, (u8)adj); }
    Write32(0x027FFF90, addr);

    MicSampleCount++;
    if (MicSampleCount >= MicSampleMaxCount)
    {
        SendIPCFifo(IpcFifoTag::Mic, 0x300D100, false);
        if (MicSampleFlags & 16u)
        {
            MicSampleCount = 0;
            NDSHost.ScheduleEvent(Event_MicSampleHle, false, 704, 0, 0);
        }
    }
    else
        NDSHost.ScheduleEvent(Event_MicSampleHle, false, 704, 0, 0);
}

void ARM7HLE::WmReply(u16 apiId, u16 status)
{
    Write16(WmFifo7to9Ptr + 0, apiId);
    Write16(WmFifo7to9Ptr + 2, status);
    SendIPCFifo(IpcFifoTag::WirelessManager, WmFifo7to9Ptr, false);
}

void ARM7HLE::WmIPCRecv(u32 data)
{
    WmMsgPtr = data;
    const u16 cmd = Read16(WmMsgPtr) & ~0x8000u;
    if (cmd < 46)
    {
        switch (cmd)
        {
        case 0: // Initialize
        {
            const u32 arm7BufPtr = Read32(WmMsgPtr + 4);
            WmStatusPtr = Read32(WmMsgPtr + 8);
            WmFifo7to9Ptr = Read32(WmMsgPtr + 12);
            Write32(arm7BufPtr + 0, WmStatusPtr);
            Write32(arm7BufPtr + 4, 0);
            Write32(arm7BufPtr + 8, WmFifo7to9Ptr);
            Write16(WmStatusPtr + 0, 2); // Idle
            Write16(WmStatusPtr + 2, 0);
            WmReply(0, 0);
            break;
        }
        case 2: // End
            Write16(WmStatusPtr + 0, 0); // Ready
            Write16(WmStatusPtr + 2, 0);
            WmReply(2, 0);
            break;
        case 10: // StartScan
        {
            WmScanChannel = Read16(WmMsgPtr + 2);
            const u16 maxTime = Read16(WmMsgPtr + 8);
            Write16(WmStatusPtr + 0, 5); // Scan
            Write16(WmStatusPtr + 2, 0);
            NDSHost.CancelEvent(Event_WifiScanHle);
            NDSHost.ScheduleEvent(Event_WifiScanHle, false, (s32)std::min<u64>((u64)maxTime * MS_CYCLES, 0x10000000ULL), 0, 0);
            return;
        }
        case 11: // EndScan
            Write16(WmStatusPtr + 0, 2); // Idle
            Write16(WmStatusPtr + 2, 0);
            WmReply(11, 0);
            break;
        default: break;
        }
        Write32(WmStatusPtr + 4, 0);
    }
    Write16(WmMsgPtr, cmd | 0x8000u);
}

void ARM7HLE::OnWifiScanEvent(u32)
{
    Write16(WmFifo7to9Ptr + 4, 0); // wl_cmd_id
    Write16(WmFifo7to9Ptr + 6, 0); // wl_result
    Write16(WmFifo7to9Ptr + 8, 4); // ParentNotFound
    for (u32 i = 0; i < 6; i++) Write8(WmFifo7to9Ptr + 10 + i, 0);
    Write16(WmFifo7to9Ptr + 16, WmScanChannel);
    Write16(WmFifo7to9Ptr + 18, 0);
    WmReply(10, 0);
    Write32(WmStatusPtr + 4, 0);
    Write16(WmMsgPtr, 0x800Au);
}

// =========================================================================
// Nitro Sound HLE
// =========================================================================

void ARM7HLE::SoundIPCRecv(u32 data)
{
    if (SndEngine == -1)
    {
        if (data >= 0x02000000u)
        {
            SndEngine = 0;
            NitroReset();
        }
        else
        {
            SndEngine = 1;
        }
    }
    if (SndEngine == 0) NitroIPCRecv(data);
}

void ARM7HLE::NitroReset()
{
    SndCmdQueue.clear();
    SndSharedMem = 0;
    SndCounter = 0;
    SndChanVol.fill(0);
    SndChanPan.fill(0);
    SndMasterPan = -1;
    SndSurroundDecay = 0;
    SndLockedMask = 0;
    SndWeakLockedMask = 0;
    SndCmdOffset = 0xFFFFFFFFu;
    SndCmdTranslate = false;

    for (int i = 0; i < 16; i++)
    {
        SndChannels[i] = NitroChannel{};
        SndChannels[i].id = (u8)i;
        SndSequences[i] = NitroSequence{};
        SndSequences[i].id = (u8)i;
    }
    for (auto& t : SndTracks) t = NitroTrack{};
    for (auto& a : SndAlarms) a = NitroAlarm{};

    // Enable Master Sound with full volume 0x7F
    NDSHost.SPU.Write16(0x04000500, 0x807Fu);
    NDSHost.CancelEvent(Event_SoundCmdHle);
    NDSHost.ScheduleEvent(Event_SoundCmdHle, false, SOUND_CMD_CYCLES, 0, 0);
}

void ARM7HLE::NitroIPCRecv(u32 data)
{
    if (data == 0) NitroProcess(false);
    else if (data >= 0x02000000u) SndCmdQueue.push_back(data);
}

void ARM7HLE::OnSoundCmdEvent(u32)
{
    NDSHost.ScheduleEvent(Event_SoundCmdHle, true, SOUND_CMD_CYCLES, 0, 0);
    NitroProcess(true);
}

void ARM7HLE::NitroRescheduleAlarms()
{
    NDSHost.CancelEvent(Event_SoundAlarmHle);
    u64 earliest = ~0ULL;
    for (int i = 0; i < 8; i++)
    {
        if (SndAlarms[i].active && SndAlarms[i].nextDue < earliest)
            earliest = SndAlarms[i].nextDue;
    }
    if (earliest != ~0ULL)
    {
        const u64 now = NDSHost.SysTimestamp;
        const s32 delay = earliest > now ? (s32)std::min<u64>(earliest - now, 0x10000000ULL) : 1;
        NDSHost.ScheduleEvent(Event_SoundAlarmHle, false, delay, 0, 0);
    }
}

void ARM7HLE::OnSoundAlarmEvent(u32)
{
    const u64 now = NDSHost.SysTimestamp;
    for (int i = 0; i < 8; i++)
    {
        NitroAlarm& a = SndAlarms[i];
        if (!a.active || a.nextDue > now) continue;
        SendIPCFifo(IpcFifoTag::Sound, (u32)i | ((u32)a.id << 8), false);
        if (a.repeat != 0)
            a.nextDue += (u64)a.repeat * 64ULL;
        else
            a.active = false;
    }
    NitroRescheduleAlarms();
}

bool ARM7HLE::NitroIsChannelPlaying(int ch) const
{
    return (NDSHost.SPU.Read32(0x04000400 + (u32)ch * 16) & (1u << 31)) != 0;
}

bool ARM7HLE::NitroIsCapturePlaying(int cap) const
{
    return (NDSHost.SPU.Read8(0x04000508 + (u32)cap) & (1u << 7)) != 0;
}

void ARM7HLE::NitroStopChannel(int ch, bool hold)
{
    u32 cnt = NDSHost.SPU.Read32(0x04000400 + (u32)ch * 16);
    cnt &= ~(1u << 31);
    if (hold) cnt |= (1u << 15);
    NDSHost.SPU.Write32(0x04000400 + (u32)ch * 16, cnt);
}

s32 ARM7HLE::NitroCalcChannelVol(s32 vol, s32 pan) const
{
    if (pan < 24)
    {
        pan += 40;
        pan *= SndSurroundDecay;
        pan += (0x7FFF - SndSurroundDecay) << 6;
        return (vol * pan) >> 21;
    }
    else if (pan >= 104)
    {
        pan -= 40;
        pan *= -SndSurroundDecay;
        pan += (0x7FFF + SndSurroundDecay) << 6;
        return (vol * pan) >> 21;
    }
    return vol;
}

void ARM7HLE::NitroSetupWave(int ch, u32 sad, u8 fmt, u8 rep, u16 pnt, u32 len, s32 vol, u8 volDiv, u16 freq, s32 pan)
{
    SndChanVol[ch] = (u8)vol;
    SndChanPan[ch] = (u8)pan;
    if (SndMasterPan >= 0) pan = SndMasterPan;
    if (SndSurroundDecay > 0 && ch != 1 && ch != 3) vol = NitroCalcChannelVol(vol, pan);

    const u32 cnt = ((u32)(fmt & 3) << 29) | ((u32)(rep & 3) << 27) | ((u32)(pan & 0x7F) << 16) |
                    ((u32)(volDiv & 3) << 8) | (u32)(vol & 0x7F);
    const u32 base = 0x04000400 + (u32)ch * 16;
    NDSHost.SPU.Write32(base + 0x0, cnt);
    NDSHost.SPU.Write16(base + 0x8, (u16)(0x10000u - freq));
    NDSHost.SPU.Write16(base + 0xA, pnt);
    NDSHost.SPU.Write32(base + 0xC, len);
    NDSHost.SPU.Write32(base + 0x4, sad);
}

void ARM7HLE::NitroSetupPsg(int ch, u8 duty, s32 vol, u8 volDiv, u16 freq, s32 pan)
{
    SndChanVol[ch] = (u8)vol;
    SndChanPan[ch] = (u8)pan;
    if (SndMasterPan >= 0) pan = SndMasterPan;
    if (SndSurroundDecay > 0 && ch != 1 && ch != 3) vol = NitroCalcChannelVol(vol, pan);

    const u32 cnt = (3u << 29) | ((u32)(duty & 7) << 24) | ((u32)(pan & 0x7F) << 16) |
                    ((u32)(volDiv & 3) << 8) | (u32)(vol & 0x7F);
    const u32 base = 0x04000400 + (u32)ch * 16;
    NDSHost.SPU.Write32(base + 0x0, cnt);
    NDSHost.SPU.Write16(base + 0x8, (u16)(0x10000u - freq));
}

void ARM7HLE::NitroSetupNoise(int ch, s32 vol, u8 volDiv, u16 freq, s32 pan)
{
    SndChanVol[ch] = (u8)vol;
    SndChanPan[ch] = (u8)pan;
    if (SndMasterPan >= 0) pan = SndMasterPan;
    if (SndSurroundDecay > 0 && ch != 1 && ch != 3) vol = NitroCalcChannelVol(vol, pan);

    const u32 cnt = (3u << 29) | ((u32)(pan & 0x7F) << 16) | ((u32)(volDiv & 3) << 8) | (u32)(vol & 0x7F);
    const u32 base = 0x04000400 + (u32)ch * 16;
    NDSHost.SPU.Write32(base + 0x0, cnt);
    NDSHost.SPU.Write16(base + 0x8, (u16)(0x10000u - freq));
}

void ARM7HLE::NitroSetFreq(int ch, u16 freq)
{
    NDSHost.SPU.Write16(0x04000408 + (u32)ch * 16, (u16)(0x10000u - freq));
}

void ARM7HLE::NitroSetVol(int ch, s32 vol, u8 volDiv)
{
    SndChanVol[ch] = (u8)vol;
    u32 cnt = NDSHost.SPU.Read32(0x04000400 + (u32)ch * 16);
    if (SndSurroundDecay > 0 && ch != 1 && ch != 3)
        vol = NitroCalcChannelVol(vol, (s32)((cnt >> 16) & 0x7F));
    cnt = (cnt & ~0x037Fu) | ((u32)(volDiv & 3) << 8) | (u32)(vol & 0x7F);
    NDSHost.SPU.Write32(0x04000400 + (u32)ch * 16, cnt);
}

void ARM7HLE::NitroSetPan(int ch, s32 pan)
{
    SndChanPan[ch] = (u8)pan;
    if (SndMasterPan >= 0) pan = SndMasterPan;
    u32 cnt = NDSHost.SPU.Read32(0x04000400 + (u32)ch * 16);
    cnt = (cnt & ~(0x7Fu << 16)) | ((u32)(pan & 0x7F) << 16);
    if (SndSurroundDecay > 0 && ch != 1 && ch != 3)
    {
        const s32 vol = NitroCalcChannelVol(SndChanVol[ch], pan);
        cnt = (cnt & ~0x7Fu) | (u32)(vol & 0x7F);
    }
    NDSHost.SPU.Write32(0x04000400 + (u32)ch * 16, cnt);
}

s32 ARM7HLE::NitroCalcRate(s32 rate)
{
    if (rate == 0x7F) return 0xFFFF;
    if (rate == 0x7E) return 0x3C00;
    if (rate < 0x32) return ((rate << 1) + 1) & 0xFFFF;
    return (0x1E00 / (0x7E - rate)) & 0xFFFF;
}

void ARM7HLE::NitroSetAttack(int ch, u8 rate)
{
    if (rate < 109)
        SndChannels[ch].attackRate = 255 - rate;
    else
    {
        static constexpr u8 kRateTbl[19] = { 0x00, 0x01, 0x05, 0x0E, 0x1A, 0x26, 0x33, 0x3F, 0x49, 0x54, 0x5C, 0x64, 0x6D, 0x74, 0x7B, 0x7F, 0x84, 0x89, 0x8F };
        const u8 clamped = rate < 109 ? 109 : (rate > 127 ? 127 : rate);
        SndChannels[ch].attackRate = kRateTbl[127 - clamped];
    }
}

void ARM7HLE::NitroSetDecay(int ch, s32 rate) { SndChannels[ch].decayRate = (u16)NitroCalcRate(rate); }
void ARM7HLE::NitroSetSustain(int ch, u8 rate) { SndChannels[ch].sustainRate = rate; }
void ARM7HLE::NitroSetRelease(int ch, s32 rate) { SndChannels[ch].releaseRate = (u16)NitroCalcRate(rate); }

void ARM7HLE::NitroUpdateHardwareChannels()
{
    for (int i = 0; i < 16; i++)
    {
        const NitroChannel& ch = SndChannels[i];
        if (!(ch.statusFlags & CH_SYNC_MASK)) continue;
        if (ch.statusFlags & CH_SYNC_STOP) NitroStopChannel(i, false);
        if (ch.statusFlags & CH_SYNC_START)
        {
            if (ch.typ == 0)
                NitroSetupWave(i, ch.dataAddrDutyCycle, ch.dataFormat, ch.repeat ? 1 : 2, ch.loopPos, ch.length, ch.volume, ch.volumeDiv, ch.frequency, ch.pan);
            else if (ch.typ == 1)
                NitroSetupPsg(i, (u8)ch.dataAddrDutyCycle, ch.volume, ch.volumeDiv, ch.frequency, ch.pan);
            else if (ch.typ == 2)
                NitroSetupNoise(i, ch.volume, ch.volumeDiv, ch.frequency, ch.pan);
            continue;
        }
        if (ch.statusFlags & CH_SYNC_TIMER) NitroSetFreq(i, ch.frequency);
        if (ch.statusFlags & CH_SYNC_VOL) NitroSetVol(i, ch.volume, ch.volumeDiv);
        if (ch.statusFlags & CH_SYNC_PAN) NitroSetPan(i, ch.pan);
    }

    for (int i = 0; i < 16; i++)
    {
        NitroChannel& ch = SndChannels[i];
        if (!(ch.statusFlags & CH_SYNC_MASK)) continue;
        if (ch.statusFlags & CH_SYNC_START)
        {
            u32 cnt = NDSHost.SPU.Read32(0x04000400 + (u32)i * 16);
            NDSHost.SPU.Write32(0x04000400 + (u32)i * 16, cnt | (1u << 31));
        }
        ch.statusFlags &= ~CH_SYNC_MASK;
    }
}

void ARM7HLE::NitroReleaseTrack(u8 trackId, u8 seqId, bool flag)
{
    const NitroSequence& seq = SndSequences[seqId];
    const NitroTrack& trk = SndTracks[trackId];
    s32 volbase3 = (s32)kBaseVolumeTable[std::min<size_t>(seq.volume, 127)]
                 + (s32)kBaseVolumeTable[std::min<size_t>(trk.volume, 127)]
                 + (s32)kBaseVolumeTable[std::min<size_t>(trk.expression, 127)];
    volbase3 = std::max(volbase3, -0x8000);
    s32 volbase1 = std::max((s32)trk.trackUnk0a + (s32)seq.seqUnk06, -0x8000);
    const s32 freqbase = (s32)trk.frequency + (((s32)trk.pitchBend * ((s32)trk.pitchBendRange << 6)) >> 7);
    s32 panbase = trk.pan;
    if (trk.trackUnk01 != 0x7F) panbase = ((panbase * trk.trackUnk01) + 64) >> 7;
    panbase = std::clamp(panbase + trk.trackUnk09, -0x80, 0x7F);

    s16 cid = trk.chanList;
    while (cid >= 0)
    {
        NitroChannel& ch = SndChannels[cid];
        ch.volBase1 = (s16)volbase1;
        if (ch.volRampPhase != 3)
        {
            ch.volBase3 = (s16)volbase3;
            ch.freqBase3 = (s16)freqbase;
            ch.panBase3 = (s8)panbase;
            ch.panBase1 = trk.trackUnk01;
            ch.modType = trk.modType;
            ch.modSpeed = trk.modSpeed;
            ch.modDepth = trk.modDepth;
            ch.modRange = trk.modRange;
            ch.modDelay = trk.modDelay;
            if (ch.noteLength == 0 && flag)
            {
                ch.priority = 1;
                ch.volRampPhase = 3;
            }
        }
        cid = ch.next;
    }
}

void ARM7HLE::NitroFinishTrack(u8 trackId, u8 seqId, s32 rate)
{
    NitroReleaseTrack(trackId, seqId, false);
    s16 cid = SndTracks[trackId].chanList;
    while (cid >= 0)
    {
        if (SndChannels[cid].statusFlags & CH_ACTIVE)
        {
            if (rate >= 0) NitroSetRelease(cid, rate & 0xFF);
            SndChannels[cid].priority = 1;
            SndChannels[cid].volRampPhase = 3;
        }
        cid = SndChannels[cid].next;
    }
}

void ARM7HLE::NitroUnlinkTrackChannels(u8 trackId)
{
    s16 cid = SndTracks[trackId].chanList;
    while (cid >= 0)
    {
        SndChannels[cid].linkedTrack = -1;
        cid = SndChannels[cid].next;
    }
    SndTracks[trackId].chanList = -1;
}

s16 ARM7HLE::NitroAllocateFreeTrack()
{
    for (int i = 0; i < 32; i++)
    {
        if (!(SndTracks[i].statusFlags & TRK_ACTIVE))
        {
            SndTracks[i].statusFlags |= TRK_ACTIVE;
            return (s16)i;
        }
    }
    return -1;
}

s16 ARM7HLE::NitroGetSeqTrackId(u8 seqId, u8 id) const
{
    if (id > 15) return -1;
    const u8 tid = SndSequences[seqId].tracks[id];
    return tid == 0xFF ? -1 : (s16)tid;
}

void ARM7HLE::NitroFinishSeqTrack(u8 seqId, u8 id)
{
    const s16 tid = NitroGetSeqTrackId(seqId, id);
    if (tid < 0) return;
    NitroFinishTrack((u8)tid, seqId, -1);
    NitroUnlinkTrackChannels((u8)tid);
    SndTracks[tid].statusFlags &= ~TRK_ACTIVE;
    SndSequences[seqId].tracks[id] = 0xFF;
}

void ARM7HLE::NitroInitSeq(u8 seqId, u32 sbnk)
{
    NitroSequence& seq = SndSequences[seqId];
    seq.statusFlags &= ~SEQ_PAUSED;
    seq.sbnkAddr = sbnk;
    seq.tempo = 0x78;
    seq.tempoRatio = 0x100;
    seq.tickCounter = 240;
    seq.volume = 127;
    seq.seqUnk06 = 0;
    seq.prio = 64;
    seq.tracks.fill(0xFF);

    if (SndSharedMem != 0)
    {
        const u32 seqdata = SndSharedMem + (u32)seq.id * 0x24u;
        Write32(seqdata + 0x40, 0);
        for (u32 i = 0; i < 16; i++)
            Write16(seqdata + 0x20 + (i << 1), 0xFFFFu);
    }
}

void ARM7HLE::NitroFinishSeq(u8 seqId)
{
    for (u8 i = 0; i < 16; i++) NitroFinishSeqTrack(seqId, i);
    SndSequences[seqId].statusFlags &= ~SEQ_ACTIVE;
}

void ARM7HLE::NitroPrepareSeq(u8 seqId, u32 noteData, u32 noteOffset, u32 sbnk)
{
    if (SndSequences[seqId].statusFlags & SEQ_ACTIVE)
        NitroFinishSeq(seqId);
    NitroInitSeq(seqId, sbnk);
    const s16 tid = NitroAllocateFreeTrack();
    if (tid < 0) return;
    NitroTrack& t0 = SndTracks[tid];
    t0.Init();
    t0.noteBuffer = noteData;
    t0.curNoteAddr = noteData + noteOffset;
    SndSequences[seqId].tracks[0] = (u8)tid;

    if (Read8(t0.curNoteAddr) == 0xFE)
    {
        const u16 mask = (u16)Read8(t0.curNoteAddr + 1) | ((u16)Read8(t0.curNoteAddr + 2) << 8);
        t0.curNoteAddr += 3;
        for (u8 i = 1; i < 16; i++)
        {
            if (!(mask & (1u << i))) continue;
            const s16 ntid = NitroAllocateFreeTrack();
            if (ntid < 0) break;
            SndTracks[ntid].Init();
            SndSequences[seqId].tracks[i] = (u8)ntid;
        }
    }

    SndSequences[seqId].statusFlags |= SEQ_ACTIVE;
    SndSequences[seqId].statusFlags &= ~SEQ_PREPARED;
    if (SndSharedMem != 0)
        Write32(SndSharedMem + 4, Read32(SndSharedMem + 4) | (1u << seqId));
}

void ARM7HLE::NitroStartSeq(u8 seqId) { SndSequences[seqId].statusFlags |= SEQ_PREPARED; }

void ARM7HLE::NitroPauseSeq(u8 seqId, bool paused)
{
    if (paused) SndSequences[seqId].statusFlags |= SEQ_PAUSED;
    else SndSequences[seqId].statusFlags &= ~SEQ_PAUSED;
    if (paused)
    {
        for (u8 i = 0; i < 16; i++)
        {
            const s16 tid = NitroGetSeqTrackId(seqId, i);
            if (tid >= 0)
            {
                NitroFinishTrack((u8)tid, seqId, 127);
                NitroUnlinkTrackChannels((u8)tid);
            }
        }
    }
}

void ARM7HLE::NitroLockChannel(u16 mask, bool weak)
{
    for (int i = 0; i < 16; i++)
    {
        if (!(mask & (1u << i)) || (SndLockedMask & (1u << i))) continue;
        if (SndChannels[i].linkedTrack >= 0) NitroUnlinkChannel(i, true);
        NitroStopChannel(i, false);
        SndChannels[i].priority = 0;
        SndChannels[i].statusFlags &= ~(CH_ACTIVE | CH_SYNC_MASK);
    }
    if (weak) SndWeakLockedMask |= mask;
    else SndLockedMask |= mask;
}

void ARM7HLE::NitroUnlockChannel(u16 mask, bool weak)
{
    if (weak) SndWeakLockedMask &= ~mask;
    else SndLockedMask &= ~mask;
}

void ARM7HLE::NitroProcessCmds()
{
    static constexpr u32 kTrans[30] = {
        0x0, 0x1, 0x4, 0x6, 0x7, 0x8, 0x9, 0xA, 0xB, 0xC, 0xD, 0xE, 0xF, 0x10, 0x11,
        0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x21, 0x1E, 0x1F, 0x20
    };
    while (!SndCmdQueue.empty())
    {
        u32 cmdBuf = SndCmdQueue.front();
        SndCmdQueue.pop_front();
        while (cmdBuf != 0)
        {
            const u32 next = Read32(cmdBuf);
            u32 cmd = Read32(cmdBuf + 4);
            if (SndCmdTranslate)
                cmd = cmd < 30 ? kTrans[cmd] : 0xFF;
            else if (cmd >= 2)
            {
                if (SndCmdOffset == 0xFFFFFFFFu)
                    SndCmdOffset = 0x1Du - cmd;
                cmd += SndCmdOffset;
            }
            const u32 a0 = Read32(cmdBuf + 8);
            const u32 a1 = Read32(cmdBuf + 12);
            const u32 a2 = Read32(cmdBuf + 16);
            const u32 a3 = Read32(cmdBuf + 20);
            if (cmd > (u32)SndCmd::ReadDriverInfo) { cmdBuf = next; continue; }

            switch ((SndCmd)cmd)
            {
            case SndCmd::StartSeq:
                NitroPrepareSeq((u8)a0, a1, a2, a3);
                NitroStartSeq((u8)a0);
                break;
            case SndCmd::StopSeq:
            {
                const u8 sid = (u8)a0;
                if (SndSequences[sid].statusFlags & SEQ_ACTIVE)
                {
                    NitroFinishSeq(sid);
                    if (SndSharedMem != 0)
                        Write32(SndSharedMem + 4, Read32(SndSharedMem + 4) & ~(1u << sid));
                }
                break;
            }
            case SndCmd::PrepareSeq:
                NitroPrepareSeq((u8)a0, a1, a2, a3);
                break;
            case SndCmd::StartPreparedSeq:
                NitroStartSeq((u8)a0);
                break;
            case SndCmd::PauseSeq:
                NitroPauseSeq((u8)a0, a1 != 0);
                break;
            case SndCmd::PlayerParam:
            {
                NitroSequence& seq = SndSequences[a0 & 0xF];
                const u32 key = (a3 << 8) | a1;
                if (key == 0x104) seq.prio = (u8)a2;
                else if (key == 0x105) seq.volume = (u8)(a2 & 0xFF);
                else if (key == 0x206) seq.seqUnk06 = (s16)(a2 & 0xFFFF);
                else if (key == 0x218) seq.tempo = (u16)a2;
                else if (key == 0x21A) seq.tempoRatio = (u16)a2;
                else if (key == 0x21C) seq.tickCounter = (u16)a2;
                break;
            }
            case SndCmd::TrackParam:
            {
                const u8 sid = (u8)a0;
                const u32 key = ((a0 >> 24) << 8) | a2;
                for (u8 i = 0; i < 16; i++)
                {
                    if (!(a1 & (1u << i))) continue;
                    const s16 tid = NitroGetSeqTrackId(sid, i);
                    if (tid < 0) continue;
                    NitroTrack& t = SndTracks[tid];
                    if (key == 0x104) t.volume = (u8)(a3 & 0xFF);
                    else if (key == 0x105) t.expression = (u8)(a3 & 0xFF);
                    else if (key == 0x106) t.pitchBend = (s8)(a3 & 0xFF);
                    else if (key == 0x107) t.pitchBendRange = (u8)a3;
                    else if (key == 0x108) t.pan = (s8)(a3 & 0xFF);
                    else if (key == 0x109) t.trackUnk09 = (s8)(a3 & 0xFF);
                    else if (key == 0x20A) t.trackUnk0a = (s16)(a3 & 0xFFFF);
                    else if (key == 0x20C) t.frequency = (s16)(a3 & 0xFFFF);
                }
                break;
            }
            case SndCmd::MuteTrack:
            {
                const u8 sid = (u8)a0;
                const bool mute = a2 != 0;
                for (u8 i = 0; i < 16; i++)
                {
                    if (!(a1 & (1u << i))) continue;
                    const s16 tid = NitroGetSeqTrackId(sid, i);
                    if (tid < 0) continue;
                    if (mute) SndTracks[tid].statusFlags |= TRK_MUTED;
                    else SndTracks[tid].statusFlags &= ~TRK_MUTED;
                }
                break;
            }
            case SndCmd::AllocatableChannel:
            {
                const u8 sid = (u8)a0;
                for (u8 i = 0; i < 16; i++)
                {
                    if (!(a1 & (1u << i))) continue;
                    const s16 tid = NitroGetSeqTrackId(sid, i);
                    if (tid < 0) continue;
                    SndTracks[tid].channelMask = (u16)a2;
                    SndTracks[tid].statusFlags |= TRK_CHAN_MASK;
                }
                break;
            }
            case SndCmd::PlayerLocalVar:
                if (SndSharedMem != 0)
                    Write16(SndSharedMem + a0 * 0x24u + a1 * 2u + 0x20u, (u16)a2);
                break;
            case SndCmd::PlayerGlobalVar:
                if (SndSharedMem != 0)
                    Write16(SndSharedMem + 0x260u + a0 * 2u, (u16)a1);
                break;
            case SndCmd::StartTimer:
            {
                for (int i = 0; i < 16; i++)
                {
                    if (!(a0 & (1u << i))) continue;
                    u32 cnt = NDSHost.SPU.Read32(0x04000400 + (u32)i * 16);
                    NDSHost.SPU.Write32(0x04000400 + (u32)i * 16, cnt | (1u << 31));
                }
                if (a1 & 1u) NDSHost.SPU.Write8(0x04000508, NDSHost.SPU.Read8(0x04000508) | 0x80u);
                if (a1 & 2u) NDSHost.SPU.Write8(0x04000509, NDSHost.SPU.Read8(0x04000509) | 0x80u);
                const u64 now = NDSHost.SysTimestamp;
                for (int i = 0; i < 8; i++)
                {
                    if (!(a2 & (1u << i))) continue;
                    SndAlarms[i].active = true;
                    const u32 delay = SndAlarms[i].repeat ? SndAlarms[i].delay : SndAlarms[i].delay;
                    SndAlarms[i].nextDue = now + (u64)std::max(1u, delay) * 64ULL;
                }
                NitroRescheduleAlarms();
                NitroReportStatus();
                break;
            }
            case SndCmd::StopTimer:
            {
                for (int i = 0; i < 8; i++)
                    if (a2 & (1u << i)) SndAlarms[i].active = false;
                NitroRescheduleAlarms();
                for (int i = 0; i < 16; i++)
                    if (a0 & (1u << i)) NitroStopChannel(i, a3 != 0);
                if (a1 & 1u) NDSHost.SPU.Write8(0x04000508, 0);
                if (a1 & 2u) NDSHost.SPU.Write8(0x04000509, 0);
                NitroReportStatus();
                break;
            }
            case SndCmd::SetupChannelPcm:
                NitroSetupWave((int)(a0 & 0xFFFFu), a1 & 0x07FFFFFFu, (u8)((a3 >> 24) & 3),
                    (u8)((a3 >> 26) & 3), (u16)(a3 & 0xFFFFu), a2 & 0x3FFFFFu,
                    (s32)((a2 >> 24) & 0x7Fu), (u8)((a2 >> 22) & 3), (u16)(a0 >> 16), (s32)((a3 >> 16) & 0x7Fu));
                break;
            case SndCmd::SetupChanelPsg:
                NitroSetupPsg((int)a0, (u8)a3, (s32)(a1 & 0x7Fu), (u8)((a1 >> 8) & 3),
                    (u16)((a2 >> 8) & 0xFFFFu), (s32)(a2 & 0x7Fu));
                break;
            case SndCmd::SetupChannelNoise:
                NitroSetupNoise((int)a0, (s32)(a1 & 0x7Fu), (u8)((a1 >> 8) & 3),
                    (u16)((a2 >> 8) & 0xFFFFu), (s32)(a2 & 0x7Fu));
                break;
            case SndCmd::SetupCapture:
            {
                const u32 num = (a2 >> 31) & 1u;
                u8 cnt = (u8)(((a2 >> 30) & 1u) << 3);
                cnt |= ((a2 >> 29) & 1u) ? 0u : 0x04u;
                cnt |= (u8)(((a2 >> 28) & 1u) << 1);
                cnt |= (u8)((a2 >> 27) & 1u);
                NDSHost.SPU.Write8(0x04000508 + num, cnt);
                NDSHost.SPU.Write32(0x04000510 + num * 8u, a0);
                NDSHost.SPU.Write16(0x04000514 + num * 8u, (u16)(a1 & 0xFFFFu));
                break;
            }
            case SndCmd::SetupAlarm:
            {
                NitroAlarm& al = SndAlarms[a0 & 7u];
                al.delay = a1;
                al.repeat = a2;
                al.id = (u8)(a3 & 0xFFu);
                al.active = false;
                break;
            }
            case SndCmd::ChannelTimer:
                for (int i = 0; i < 16; i++)
                    if (a0 & (1u << i)) NitroSetFreq(i, (u16)a1);
                break;
            case SndCmd::ChannelVolume:
                for (int i = 0; i < 16; i++)
                    if (a0 & (1u << i)) NitroSetVol(i, (s32)a1, (u8)a2);
                break;
            case SndCmd::ChannelPan:
                for (int i = 0; i < 16; i++)
                    if (a0 & (1u << i)) NitroSetPan(i, (s32)a1);
                break;
            case SndCmd::SurroundDecay:
            {
                SndSurroundDecay = (s32)a0;
                for (int i = 0; i < 16; i++)
                {
                    if (i == 1 || i == 3) continue;
                    u32 cnt = NDSHost.SPU.Read32(0x04000400 + (u32)i * 16);
                    const s32 vol = NitroCalcChannelVol(SndChanVol[i], (s32)((cnt >> 16) & 0x7Fu));
                    NDSHost.SPU.Write32(0x04000400 + (u32)i * 16, (cnt & ~0x7Fu) | (u32)(vol & 0x7Fu));
                }
                break;
            }
            case SndCmd::MasterVolume:
                NDSHost.SPU.Write16(0x04000500, (NDSHost.SPU.Read16(0x04000500) & ~0x7Fu) | (a0 & 0x7Fu));
                break;
            case SndCmd::MasterPan:
                SndMasterPan = (s32)a0;
                for (int i = 0; i < 16; i++)
                {
                    const u8 pan = SndMasterPan >= 0 ? (u8)(SndMasterPan & 0xFF) : SndChanPan[i];
                    u32 cnt = NDSHost.SPU.Read32(0x04000400 + (u32)i * 16);
                    NDSHost.SPU.Write32(0x04000400 + (u32)i * 16, (cnt & ~(0x7Fu << 16)) | ((u32)(pan & 0x7Fu) << 16));
                }
                break;
            case SndCmd::OutputSelector:
            {
                u16 cnt = NDSHost.SPU.Read16(0x04000500);
                cnt = (u16)((cnt & 0x807Fu) | ((a0 & 3u) << 8) | ((a1 & 3u) << 10) | ((a2 & 1u) << 12) | ((a3 & 1u) << 13) | 0x8000u);
                NDSHost.SPU.Write16(0x04000500, cnt);
                break;
            }
            case SndCmd::InvalidateSeq:
                for (u8 i = 0; i < 16; i++)
                {
                    if (!(SndSequences[i].statusFlags & SEQ_ACTIVE)) continue;
                    for (u8 j = 0; j < 16; j++)
                    {
                        const s16 tid = NitroGetSeqTrackId(i, j);
                        if (tid >= 0 && a0 <= SndTracks[tid].curNoteAddr && SndTracks[tid].curNoteAddr <= a1)
                        {
                            NitroFinishSeq(i);
                            break;
                        }
                    }
                }
                break;
            case SndCmd::InvalidateBank:
                for (u8 i = 0; i < 16; i++)
                    if ((SndSequences[i].statusFlags & SEQ_ACTIVE) && a0 <= SndSequences[i].sbnkAddr && SndSequences[i].sbnkAddr <= a1)
                        NitroFinishSeq(i);
                break;
            case SndCmd::InvalidateWave:
            {
                bool drained = false;
                for (int i = 0; i < 16; i++)
                {
                    if ((SndChannels[i].statusFlags & CH_ACTIVE) && SndChannels[i].typ == 0 &&
                        a0 <= SndChannels[i].dataAddrDutyCycle && SndChannels[i].dataAddrDutyCycle <= a1)
                    {
                        if (!drained)
                        {
                            extern void SyncSpuWorker(SPU& spu);
                            SyncSpuWorker(NDSHost.SPU);
                            drained = true;
                        }
                        SndChannels[i].statusFlags &= ~CH_START;
                        NitroStopChannel(i, false);
                    }
                }
                break;
            }
            case SndCmd::LockChannel: NitroLockChannel((u16)a0, (a1 & 1u) != 0); break;
            case SndCmd::UnlockChannel: NitroUnlockChannel((u16)a0, (a1 & 1u) != 0); break;
            case SndCmd::StopUnlockedChannel:
            {
                const u16 stopMask = (u16)(a0 & ~(u32)(SndLockedMask | SndWeakLockedMask));
                for (int i = 0; i < 16; i++)
                    if (stopMask & (1u << i)) NitroStopChannel(i, false);
                break;
            }
            case SndCmd::SetSharedWork: SndSharedMem = a0; break;
            case SndCmd::ReadDriverInfo:
                for (u32 i = 0; i < 16; i++)
                    Write32(a0 + 0x1180u + i * 4u, NDSHost.SPU.Read32(0x04000400 + i * 16u));
                Write32(a0 + 0x11C4u, SndLockedMask);
                break;
            default: break;
            }
            cmdBuf = next;
        }
        if (SndSharedMem != 0)
            Write32(SndSharedMem, Read32(SndSharedMem) + 1);
    }
}

bool ARM7HLE::NitroReadInstrument(u32 sbnk, s32 index, u8 tune, u8 out[16]) const
{
    if (index < 0) return false;
    const u32 numInstr = Read32(sbnk + 0x38);
    if ((u32)index >= numInstr) return false;
    const u32 val = Read32(sbnk + 0x3C + ((u32)index << 2));
    out[0] = (u8)val;
    if (out[0] >= 1 && out[0] <= 5)
    {
        const u32 addr = sbnk + (val >> 8);
        for (int i = 0; i < 5; i++)
        {
            const u16 w = Read16(addr + (u32)(i << 1));
            out[2 + i * 2] = (u8)(w & 0xFF);
            out[3 + i * 2] = (u8)(w >> 8);
        }
        return true;
    }
    if (out[0] == 16)
    {
        u32 addr = sbnk + (val >> 8);
        const u8 lower = Read8(addr), upper = Read8(addr + 1);
        if (tune < lower || tune > upper) return false;
        addr += (u32)(tune - lower) * 0xCu + 2u;
        for (int i = 0; i < 6; i++)
        {
            const u16 w = Read16(addr + (u32)(i << 1));
            out[i * 2] = (u8)(w & 0xFF);
            out[i * 2 + 1] = (u8)(w >> 8);
        }
        return true;
    }
    if (out[0] == 17)
    {
        u32 addr = sbnk + (val >> 8);
        int num = -1;
        for (u32 i = 0; i < 8; i++)
        {
            if (tune <= Read8(addr + i)) { num = (int)i; break; }
        }
        if (num < 0) return false;
        addr += (u32)num * 0xCu + 8u;
        for (int i = 0; i < 6; i++)
        {
            const u16 w = Read16(addr + (u32)(i << 1));
            out[i * 2] = (u8)(w & 0xFF);
            out[i * 2 + 1] = (u8)(w >> 8);
        }
        return true;
    }
    return false;
}

void ARM7HLE::NitroInitInstrChannel(int ch, s32 len)
{
    NitroChannel& c = SndChannels[ch];
    c.baseVolume = -92544;
    c.volRampPhase = 0;
    c.noteLength = len;
    c.modCount1 = 0;
    c.modCount2 = 0;
    c.statusFlags |= CH_ACTIVE | CH_START;
}

bool ARM7HLE::NitroSetupInstrument(int ch, u8 tune, u8 speed, s32 len, u32 sbnk, const u8 data[16])
{
    u8 release = data[0x0A];
    if (release == 0xFF) { release = 0; len = -1; }
    const u16 w1 = (u16)data[2] | ((u16)data[3] << 8);
    const u16 w2 = (u16)data[4] | ((u16)data[5] << 8);

    if (data[0] == 1 || data[0] == 4)
    {
        u32 swav;
        if (data[0] != 1)
        {
            swav = (u32)w1 | ((u32)w2 << 16);
        }
        else
        {
            const u32 swar = Read32(sbnk + 0x18 + ((u32)w2 << 3));
            if (swar == 0 || swar >= 0x03000000u) return false;
            const u32 numSamples = Read32(swar + 0x38);
            if (w1 >= numSamples) return false;
            swav = Read32(swar + 0x3C + ((u32)w1 << 2));
            if (swav == 0) return false;
            if (swav < 0x02000000u) swav += swar;
        }
        if (swav == 0 || swav >= 0x03000000u) return false;
        NitroChannel& c = SndChannels[ch];
        c.typ = 0;
        c.dataFormat = Read8(swav);
        c.repeat = Read8(swav + 1);
        c.sampleRate = Read16(swav + 2);
        c.swavFrequency = Read16(swav + 4);
        c.loopPos = Read16(swav + 6);
        c.length = Read32(swav + 8);
        c.dataAddrDutyCycle = swav + 0xC;
    }
    else if (data[0] == 2)
    {
        if (ch < 8 || ch > 13) return false;
        SndChannels[ch].typ = 1;
        SndChannels[ch].dataAddrDutyCycle = w1;
        SndChannels[ch].swavFrequency = 0x1F46;
    }
    else if (data[0] == 3)
    {
        if (ch < 14 || ch > 15) return false;
        SndChannels[ch].typ = 2;
        SndChannels[ch].swavFrequency = 0x1F46;
    }
    else return false;

    NitroInitInstrChannel(ch, len);
    SndChannels[ch].freqBase2 = tune;
    SndChannels[ch].freqBase1 = data[0x06];
    SndChannels[ch].volBase2 = speed;
    NitroSetAttack(ch, data[0x07]);
    NitroSetDecay(ch, data[0x08]);
    NitroSetSustain(ch, data[0x09]);
    NitroSetRelease(ch, release);
    SndChannels[ch].panBase2 = (s8)((s32)data[0x0B] - 64);
    return true;
}

s16 ARM7HLE::NitroAllocateChannel(u16 mask, u8 prio, bool flag, u8 trackId)
{
    static constexpr u8 kOrder[16] = { 4, 5, 6, 7, 2, 0, 3, 1, 8, 9, 10, 11, 14, 12, 15, 13 };
    static constexpr u8 kVolDiv[4] = { 0, 1, 2, 4 };

    mask &= ~SndLockedMask;
    if (!flag) mask &= ~SndWeakLockedMask;
    s16 ret = -1;
    for (u8 id : kOrder)
    {
        if (!(mask & (1u << id))) continue;
        if (ret < 0) { ret = id; continue; }
        const NitroChannel& c = SndChannels[id];
        const NitroChannel& rc = SndChannels[ret];
        if (c.priority > rc.priority) continue;
        if (c.priority == rc.priority)
        {
            const u32 v1 = ((u32)c.volume << 4) >> kVolDiv[c.volumeDiv & 3];
            const u32 v2 = ((u32)rc.volume << 4) >> kVolDiv[rc.volumeDiv & 3];
            if (v1 >= v2) continue;
        }
        ret = id;
    }
    if (ret < 0 || prio < SndChannels[ret].priority) return -1;
    if (SndChannels[ret].linkedTrack >= 0) NitroUnlinkChannel(ret, false);

    NitroChannel& rc = SndChannels[ret];
    rc.statusFlags = CH_SYNC_STOP | CH_AUTO_SWEEP;
    rc.next = -1;
    rc.linkedTrack = trackId;
    rc.noteLength = 0;
    rc.priority = prio;
    rc.volume = 127;
    rc.volumeDiv = 0;
    rc.freqBase2 = 60;
    rc.freqBase1 = 60;
    rc.volBase2 = 127;
    rc.panBase2 = 0;
    rc.volBase3 = 0;
    rc.volBase1 = 0;
    rc.freqBase3 = 0;
    rc.panBase3 = 0;
    rc.panBase1 = 127;
    rc.freqRampTarget = 0;
    rc.freqRampLen = 0;
    rc.freqRampPos = 0;
    NitroSetAttack(ret, 127);
    NitroSetDecay(ret, 127);
    NitroSetSustain(ret, 127);
    NitroSetRelease(ret, 127);
    rc.modType = 0;
    rc.modDepth = 0;
    rc.modRange = 1;
    rc.modSpeed = 16;
    rc.modDelay = 0;
    return ret;
}

void ARM7HLE::NitroTrackKeyOn(u8 trackId, u8 seqId, u8 tune, u8 speed, s32 len)
{
    NitroTrack& trk = SndTracks[trackId];
    s16 ch = -1;
    if (trk.statusFlags & TRK_TIE)
    {
        ch = trk.chanList;
        if (ch >= 0)
        {
            SndChannels[ch].freqBase2 = tune;
            SndChannels[ch].volBase2 = speed;
        }
    }
    if (ch < 0)
    {
        u8 instr[16] {};
        if (!NitroReadInstrument(SndSequences[seqId].sbnkAddr, trk.instrIndex, tune, instr)) return;
        u16 chanmask = (instr[0] == 1 || instr[0] == 4) ? 0xFFFFu : (instr[0] == 2 ? 0x3F00u : (instr[0] == 3 ? 0xC000u : 0));
        if (!chanmask) return;
        chanmask &= trk.channelMask;
        ch = NitroAllocateChannel(chanmask, trk.priority, (trk.statusFlags & TRK_CHAN_MASK) != 0, trackId);
        if (ch < 0) return;
        const s32 nlen = (trk.statusFlags & TRK_TIE) ? -1 : len;
        if (!NitroSetupInstrument(ch, tune, speed, nlen, SndSequences[seqId].sbnkAddr, instr))
        {
            SndChannels[ch].priority = 0;
            SndChannels[ch].linkedTrack = -1;
            return;
        }
        SndChannels[ch].next = trk.chanList;
        trk.chanList = ch;
    }

    if (trk.attackRate != 0xFF) NitroSetAttack(ch, trk.attackRate);
    if (trk.decayRate != 0xFF) NitroSetDecay(ch, trk.decayRate);
    if (trk.sustainRate != 0xFF) NitroSetSustain(ch, trk.sustainRate);
    if (trk.releaseRate != 0xFF) NitroSetRelease(ch, trk.releaseRate);

    NitroChannel& c = SndChannels[ch];
    c.freqRampTarget = trk.sweepPitch;
    if (trk.statusFlags & TRK_PORTAMENTO)
        c.freqRampTarget = (s16)(c.freqRampTarget + (((s32)trk.trackUnk14 - (s32)tune) << 6));
    if (trk.portamentoTime == 0)
    {
        c.freqRampLen = len;
        c.statusFlags &= ~CH_AUTO_SWEEP;
    }
    else
    {
        s32 time = (s32)trk.portamentoTime * trk.portamentoTime;
        s32 target = c.freqRampTarget < 0 ? -(s32)c.freqRampTarget : (s32)c.freqRampTarget;
        c.freqRampLen = (time * target) >> 11;
    }
    c.freqRampPos = 0;
}

u32 ARM7HLE::NitroGetNoteParamAddr(u8 seqId, u8 idx) const
{
    if (SndSharedMem == 0) return 0;
    if (idx >= 0x10) return SndSharedMem + 0x260u + ((u32)(idx - 0x10) << 1);
    return SndSharedMem + 0x20u + (u32)SndSequences[seqId].id * 0x24u + ((u32)idx << 1);
}

u32 ARM7HLE::NitroReadNoteOpParam(u8 trackId, u8 seqId, int typ)
{
    u32 addr = SndTracks[trackId].curNoteAddr;
    u32 ret = 0;
    switch (typ)
    {
    case 0: ret = Read8(addr); addr += 1; break;
    case 1: ret = (u32)Read8(addr) | ((u32)Read8(addr + 1) << 8); addr += 2; break;
    case 2:
        for (;;)
        {
            const u8 b = Read8(addr++);
            ret = (ret << 7) | (b & 0x7Fu);
            if (!(b & 0x80u)) break;
        }
        break;
    case 3:
    {
        const s16 v1 = (s16)((u16)Read8(addr) | ((u16)Read8(addr + 1) << 8));
        const s16 v2 = (s16)((u16)Read8(addr + 2) | ((u16)Read8(addr + 3) << 8));
        addr += 4;
        const u16 cnt = NitroUpdateCounter();
        ret = (u32)((s32)v1 + (((((s32)v2 - (s32)v1) + 1) * (s32)cnt) >> 16));
        break;
    }
    case 4:
    {
        const u8 idx = Read8(addr++);
        const u32 paddr = NitroGetNoteParamAddr(seqId, idx);
        ret = paddr ? (u32)(s32)(s16)Read16(paddr) : 0;
        break;
    }
    default: break;
    }
    SndTracks[trackId].curNoteAddr = addr;
    return ret;
}

s32 ARM7HLE::NitroUpdateTrack(u8 trackId, u8 seqId, u8, bool process)
{
    NitroTrack& trk = SndTracks[trackId];
    for (s16 cid = trk.chanList; cid >= 0; cid = SndChannels[cid].next)
    {
        if (SndChannels[cid].noteLength > 0) SndChannels[cid].noteLength--;
        if (!(SndChannels[cid].statusFlags & CH_AUTO_SWEEP) && SndChannels[cid].freqRampPos < SndChannels[cid].freqRampLen)
            SndChannels[cid].freqRampPos++;
    }

    if (trk.statusFlags & TRK_NOTE_FINISH_WAIT)
    {
        if (trk.chanList >= 0) return 0;
        trk.statusFlags &= ~TRK_NOTE_FINISH_WAIT;
    }
    if (trk.restCounter > 0)
    {
        if (--trk.restCounter > 0) return 0;
    }

    int opLimit = 4096;
    while (trk.restCounter == 0 && !(trk.statusFlags & TRK_NOTE_FINISH_WAIT))
    {
        if (--opLimit < 0)
        {
            trk.curNoteAddr = 0;
            return -1;
        }
        bool cond = true;
        int paramType = 2;
        u8 op = Read8(trk.curNoteAddr++);
        if (op == 0xA2) { op = Read8(trk.curNoteAddr++); cond = (trk.statusFlags & TRK_CMP) != 0; }
        if (op == 0xA0) { op = Read8(trk.curNoteAddr++); paramType = 3; }
        if (op == 0xA1) { op = Read8(trk.curNoteAddr++); paramType = 4; }

        if (!(op & 0x80u))
        {
            const u8 speed = Read8(trk.curNoteAddr++);
            const s32 len = (s32)NitroReadNoteOpParam(trackId, seqId, paramType);
            if (!cond) continue;
            const u8 tune = (u8)std::clamp((s32)op + (s32)trk.transpose, 0, 127);
            if (!(trk.statusFlags & TRK_MUTED) && process)
                NitroTrackKeyOn(trackId, seqId, tune, speed, len <= 0 ? -1 : len);
            trk.trackUnk14 = tune;
            if (trk.statusFlags & TRK_NOTE_WAIT)
            {
                trk.restCounter = len;
                if (len == 0) trk.statusFlags |= TRK_NOTE_FINISH_WAIT;
            }
        }
        else switch (op & 0xF0u)
        {
        case 0x80:
        {
            const s32 param = (s32)NitroReadNoteOpParam(trackId, seqId, paramType);
            if (cond)
            {
                if (op == 0x80) trk.restCounter = param;
                else if (op == 0x81 && param < 0x10000) trk.instrIndex = (u16)param;
            }
            break;
        }
        case 0x90:
            if (op == 0x93)
            {
                const u8 tnum = Read8(trk.curNoteAddr);
                const u32 taddr = (u32)Read8(trk.curNoteAddr + 1) | ((u32)Read8(trk.curNoteAddr + 2) << 8) | ((u32)Read8(trk.curNoteAddr + 3) << 16);
                trk.curNoteAddr += 4;
                if (cond)
                {
                    const s16 ntid = NitroGetSeqTrackId(seqId, tnum);
                    if (ntid >= 0 && ntid != trackId)
                    {
                        NitroFinishTrack((u8)ntid, seqId, -1);
                        NitroUnlinkTrackChannels((u8)ntid);
                        SndTracks[ntid].noteBuffer = trk.noteBuffer;
                        SndTracks[ntid].curNoteAddr = trk.noteBuffer + taddr;
                    }
                }
            }
            else if (op == 0x94)
            {
                const u32 jaddr = (u32)Read8(trk.curNoteAddr) | ((u32)Read8(trk.curNoteAddr + 1) << 8) | ((u32)Read8(trk.curNoteAddr + 2) << 16);
                trk.curNoteAddr += 3;
                if (cond) trk.curNoteAddr = trk.noteBuffer + jaddr;
            }
            else if (op == 0x95)
            {
                const u32 jaddr = (u32)Read8(trk.curNoteAddr) | ((u32)Read8(trk.curNoteAddr + 1) << 8) | ((u32)Read8(trk.curNoteAddr + 2) << 16);
                trk.curNoteAddr += 3;
                if (cond && trk.loopLevel < 3)
                {
                    trk.loopAddr[trk.loopLevel] = trk.curNoteAddr;
                    trk.loopLevel++;
                    trk.curNoteAddr = trk.noteBuffer + jaddr;
                }
            }
            break;
        case 0xB0:
        {
            const u8 idx = Read8(trk.curNoteAddr++);
            if (paramType == 2) paramType = 1;
            s16 param = (s16)NitroReadNoteOpParam(trackId, seqId, paramType);
            const u32 paddr = NitroGetNoteParamAddr(seqId, idx);
            if (cond && paddr != 0)
            {
                const s16 v = (s16)Read16(paddr);
                if (op == 0xB0) Write16(paddr, (u16)param);
                else if (op == 0xB1) Write16(paddr, (u16)(v + param));
                else if (op == 0xB2) Write16(paddr, (u16)(v - param));
                else if (op == 0xB3) Write16(paddr, (u16)(v * param));
                else if (op == 0xB4) Write16(paddr, (u16)(param ? (s16)(v / param) : 0));
                else if (op == 0xB5)
                {
                    if (param >= 0) Write16(paddr, param < 16 ? (u16)((u16)v << param) : 0);
                    else Write16(paddr, (-param < 16) ? (u16)(v >> (-param)) : (u16)(v < 0 ? -1 : 0));
                }
                else if (op == 0xB6)
                {
                    const bool neg = param < 0;
                    const s32 lim = neg ? -param : param;
                    const s32 cnt = NitroUpdateCounter();
                    const s32 r = (cnt * (lim + 1)) >> 16;
                    Write16(paddr, (u16)(neg ? -r : r));
                }
                else if (op == 0xB8) { if (v == param) trk.statusFlags |= TRK_CMP; else trk.statusFlags &= ~TRK_CMP; }
                else if (op == 0xB9) { if (v >= param) trk.statusFlags |= TRK_CMP; else trk.statusFlags &= ~TRK_CMP; }
                else if (op == 0xBA) { if (v >  param) trk.statusFlags |= TRK_CMP; else trk.statusFlags &= ~TRK_CMP; }
                else if (op == 0xBB) { if (v <= param) trk.statusFlags |= TRK_CMP; else trk.statusFlags &= ~TRK_CMP; }
                else if (op == 0xBC) { if (v <  param) trk.statusFlags |= TRK_CMP; else trk.statusFlags &= ~TRK_CMP; }
                else if (op == 0xBD) { if (v != param) trk.statusFlags |= TRK_CMP; else trk.statusFlags &= ~TRK_CMP; }
            }
            break;
        }
        case 0xC0:
        case 0xD0:
        {
            if (paramType == 2) paramType = 0;
            const u8 param = (u8)NitroReadNoteOpParam(trackId, seqId, paramType);
            if (cond)
            {
                if (op == 0xC0) trk.pan = (s8)((s8)param - 64);
                else if (op == 0xC1) trk.volume = param;
                else if (op == 0xC2) SndSequences[seqId].volume = param;
                else if (op == 0xC3) trk.transpose = (s8)param;
                else if (op == 0xC4) trk.pitchBend = (s8)param;
                else if (op == 0xC5) trk.pitchBendRange = param;
                else if (op == 0xC6) trk.priority = param;
                else if (op == 0xC7) { if (param & 1) trk.statusFlags |= TRK_NOTE_WAIT; else trk.statusFlags &= ~TRK_NOTE_WAIT; }
                else if (op == 0xC8)
                {
                    if (param & 1) trk.statusFlags |= TRK_TIE; else trk.statusFlags &= ~TRK_TIE;
                    NitroFinishTrack(trackId, seqId, -1);
                    NitroUnlinkTrackChannels(trackId);
                }
                else if (op == 0xC9) { trk.trackUnk14 = (u8)((s8)param + trk.transpose); trk.statusFlags |= TRK_PORTAMENTO; }
                else if (op == 0xCA) trk.modDepth = param;
                else if (op == 0xCB) trk.modSpeed = param;
                else if (op == 0xCC) trk.modType = param;
                else if (op == 0xCD) trk.modRange = param;
                else if (op == 0xCE) { if (param & 1) trk.statusFlags |= TRK_PORTAMENTO; else trk.statusFlags &= ~TRK_PORTAMENTO; }
                else if (op == 0xCF) trk.portamentoTime = param;
                else if (op == 0xD0) trk.attackRate = param;
                else if (op == 0xD1) trk.decayRate = param;
                else if (op == 0xD2) trk.sustainRate = param;
                else if (op == 0xD3) trk.releaseRate = param;
                else if (op == 0xD4 && trk.loopLevel < 3)
                {
                    trk.loopAddr[trk.loopLevel] = trk.curNoteAddr;
                    trk.loopCount[trk.loopLevel] = param;
                    trk.loopLevel++;
                }
                else if (op == 0xD5) trk.expression = param;
            }
            break;
        }
        case 0xE0:
        {
            if (paramType == 2) paramType = 1;
            const s16 param = (s16)NitroReadNoteOpParam(trackId, seqId, paramType);
            if (cond)
            {
                if (op == 0xE0) trk.modDelay = (u16)param;
                else if (op == 0xE1) SndSequences[seqId].tempo = (u16)param;
                else if (op == 0xE3) trk.sweepPitch = param;
            }
            break;
        }
        case 0xF0:
            if (cond)
            {
                if (op == 0xFC && trk.loopLevel != 0)
                {
                    const u8 lvl = trk.loopLevel - 1;
                    if (trk.loopCount[lvl] != 0)
                    {
                        if (--trk.loopCount[lvl] == 0) trk.loopLevel--;
                        else trk.curNoteAddr = trk.loopAddr[lvl];
                    }
                    else
                    {
                        trk.curNoteAddr = trk.loopAddr[lvl];
                    }
                }
                else if (op == 0xFD && trk.loopLevel != 0)
                {
                    trk.loopLevel--;
                    trk.curNoteAddr = trk.loopAddr[trk.loopLevel];
                }
                else if (op == 0xFF) return -1;
            }
            break;
        default: break;
        }
    }
    return 0;
}

bool ARM7HLE::NitroUpdateSeqTracks(u8 seqId, bool process)
{
    bool ret = true;
    for (u8 i = 0; i < 16; i++)
    {
        const s16 tid = NitroGetSeqTrackId(seqId, i);
        if (tid >= 0 && SndTracks[tid].curNoteAddr != 0)
        {
            if (NitroUpdateTrack((u8)tid, seqId, i, process) == 0) { ret = false; continue; }
            NitroFinishSeqTrack(seqId, i);
        }
    }
    return ret;
}

void ARM7HLE::NitroUpdateSeq(u8 seqId)
{
    NitroSequence& seq = SndSequences[seqId];
    u32 cnt = 0;
    while (seq.tickCounter >= 240) { seq.tickCounter -= 240; cnt++; }
    u32 i = 0;
    while (i < cnt)
    {
        if (NitroUpdateSeqTracks(seqId, true)) { NitroFinishSeq(seqId); break; }
        i++;
    }
    if (SndSharedMem != 0)
    {
        const u32 addr = SndSharedMem + 0x40u + (u32)seqId * 0x24u;
        Write32(addr, Read32(addr) + i);
    }
    seq.tickCounter = (u16)(seq.tickCounter + (((s32)seq.tempo * (s32)seq.tempoRatio) >> 8));
}

void ARM7HLE::NitroProcessSeqs(bool update)
{
    u32 activeMask = 0;
    for (u8 i = 0; i < 16; i++)
    {
        if (!(SndSequences[i].statusFlags & SEQ_ACTIVE)) continue;
        if (SndSequences[i].statusFlags & SEQ_PREPARED)
        {
            if (update && !(SndSequences[i].statusFlags & SEQ_PAUSED))
                NitroUpdateSeq(i);
            for (u8 j = 0; j < 16; j++)
            {
                const s16 tid = NitroGetSeqTrackId(i, j);
                if (tid >= 0) NitroReleaseTrack((u8)tid, i, true);
            }
        }
        if (SndSequences[i].statusFlags & SEQ_ACTIVE) activeMask |= 1u << i;
    }
    if (SndSharedMem != 0) Write32(SndSharedMem + 4, activeMask);
}

void ARM7HLE::NitroUnlinkChannel(int ch, bool unlink)
{
    const s16 trackId = SndChannels[ch].linkedTrack;
    if (trackId < 0) return;
    if (unlink) { SndChannels[ch].priority = 0; SndChannels[ch].linkedTrack = -1; }
    if (SndTracks[trackId].chanList == ch) { SndTracks[trackId].chanList = SndChannels[ch].next; return; }
    s16 cur = SndTracks[trackId].chanList;
    while (cur >= 0)
    {
        if (SndChannels[cur].next == ch) { SndChannels[cur].next = SndChannels[ch].next; return; }
        cur = SndChannels[cur].next;
    }
}

s32 ARM7HLE::NitroVolRamp(int ch, bool update)
{
    NitroChannel& c = SndChannels[ch];
    if (update)
    {
        if (c.volRampPhase == 0)
        {
            c.baseVolume = -(((-c.baseVolume) * (s32)c.attackRate) >> 8);
            if (c.baseVolume == 0) c.volRampPhase = 1;
        }
        else if (c.volRampPhase == 1)
        {
            c.baseVolume -= c.decayRate;
            const s32 target = ((s32)kBaseVolumeTable[c.sustainRate & 0x7Fu]) << 7;
            if (c.baseVolume <= target) { c.baseVolume = target; c.volRampPhase = 2; }
        }
        else if (c.volRampPhase == 3)
        {
            c.baseVolume -= c.releaseRate;
        }
    }
    return c.baseVolume >> 7;
}

s32 ARM7HLE::NitroFreqRamp(int ch, bool update)
{
    NitroChannel& c = SndChannels[ch];
    if (c.freqRampTarget == 0 || c.freqRampPos >= c.freqRampLen || c.freqRampLen == 0) return 0;
    const s64 tmp = (s64)c.freqRampTarget * (s64)(c.freqRampLen - c.freqRampPos);
    const s32 ret = (s32)(tmp / c.freqRampLen);
    if (update && (c.statusFlags & CH_AUTO_SWEEP)) c.freqRampPos++;
    return ret;
}

s32 ARM7HLE::NitroModulation(int ch, bool update)
{
    static constexpr s8 kModTbl[33] = {
        0x00, 0x06, 0x0C, 0x13, 0x19, 0x1F, 0x25, 0x2B, 0x31, 0x36, 0x3C, 0x41, 0x47, 0x4C, 0x51, 0x55,
        0x5A, 0x5E, 0x62, 0x66, 0x6A, 0x6D, 0x70, 0x73, 0x75, 0x78, 0x7A, 0x7B, 0x7D, 0x7E, 0x7E, 0x7F, 0x00
    };
    NitroChannel& c = SndChannels[ch];
    s64 modfactor = 0;
    if (c.modDepth != 0 && c.modCount1 >= c.modDelay)
    {
        const u32 idx = c.modCount2 >> 8;
        if (idx < 32) modfactor = kModTbl[idx];
        else if (idx < 64) modfactor = kModTbl[64 - idx];
        else if (idx < 96) modfactor = -kModTbl[idx - 64];
        else modfactor = -kModTbl[32 - (idx - 96)];
        modfactor = modfactor * c.modDepth * c.modRange;
    }
    if (modfactor != 0)
    {
        if (c.modType == 0 || c.modType == 2) modfactor <<= 6;
        else if (c.modType == 1) modfactor *= 60;
        modfactor >>= 14;
    }
    if (update)
    {
        if (c.modCount1 < c.modDelay) c.modCount1++;
        else
        {
            u32 cnt = ((u32)c.modCount2 + ((u32)c.modSpeed << 6)) >> 8;
            while (cnt >= 128) cnt -= 128;
            c.modCount2 = (u16)(((c.modCount2 + ((u16)c.modSpeed << 6)) & 0x00FFu) | (cnt << 8));
        }
    }
    return (s32)modfactor;
}

u16 ARM7HLE::NitroCalcVolume(s32 vol)
{
    vol = std::clamp(vol, -723, 0);
    const u16 ret = kVolumeTable[vol + 723];
    u16 div = 0;
    if (vol < -240) div = 3;
    else if (vol < -120) div = 2;
    else if (vol < -60) div = 1;
    return (u16)((div << 8) | ret);
}

u16 ARM7HLE::NitroCalcFreq(u32 swavFreq, s32 freq)
{
    freq = -freq;
    s32 div = 0;
    while (freq < 0) { div--; freq += 768; }
    while (freq >= 768) { div++; freq -= 768; }
    u64 pitch = (u64)(kPitchTable[freq] + 0x10000u) * (u64)swavFreq;
    div -= 16;
    if (div <= 0) pitch >>= -div;
    else if (div < 32) { pitch <<= div; if (pitch == 0) return 0xFFFFu; }
    else return 0xFFFFu;
    return (u16)std::clamp<u64>(pitch, 0x10u, 0xFFFFu);
}

void ARM7HLE::NitroUpdateChannels(bool updateRamps)
{
    for (int i = 0; i < 16; i++)
    {
        NitroChannel& c = SndChannels[i];
        if (!(c.statusFlags & CH_ACTIVE)) continue;
        if (c.statusFlags & CH_START)
        {
            c.statusFlags |= CH_SYNC_START;
            c.statusFlags &= ~CH_START;
        }
        else if (!NitroIsChannelPlaying(i))
        {
            if (c.linkedTrack >= 0) NitroUnlinkChannel(i, true);
            else c.priority = 0;
            c.volume = 0; c.volumeDiv = 0; c.statusFlags &= ~CH_ACTIVE;
            continue;
        }

        s32 vol = kBaseVolumeTable[c.volBase2 & 0x7Fu];
        s32 freq = ((s32)c.freqBase2 - (s32)c.freqBase1) << 6;
        s32 pan = 0;
        vol += NitroVolRamp(i, updateRamps);
        freq += NitroFreqRamp(i, updateRamps);
        vol += c.volBase3 + c.volBase1;
        freq += c.freqBase3;
        const s32 mod = NitroModulation(i, updateRamps);
        if (c.modType == 0) freq += mod;
        else if (c.modType == 1) { if (vol > -0x8000) vol += mod; }
        else if (c.modType == 2) pan += mod;
        if (c.panBase1 != 0x7F) pan = (pan * c.panBase1 + 64) >> 7;
        pan += c.panBase3;

        if (c.volRampPhase == 3 && vol <= -0x2D3)
        {
            c.statusFlags = (c.statusFlags & ~(CH_SYNC_MASK | CH_ACTIVE)) | CH_SYNC_STOP;
            if (c.linkedTrack >= 0) NitroUnlinkChannel(i, true);
            else c.priority = 0;
            c.volume = 0; c.volumeDiv = 0;
            continue;
        }

        const u16 finalVol = NitroCalcVolume(vol);
        u16 finalFreq = NitroCalcFreq(c.swavFrequency, freq);
        if (c.typ == 1) finalFreq &= 0xFFFCu;
        const u8 finalPan = (u8)std::clamp(pan + 64, 0, 127);
        if (finalVol != ((u16)c.volume | ((u16)c.volumeDiv << 8)))
        {
            c.volume = (u8)(finalVol & 0xFF);
            c.volumeDiv = (u8)(finalVol >> 8);
            c.statusFlags |= CH_SYNC_VOL;
        }
        if (finalFreq != c.frequency) { c.frequency = finalFreq; c.statusFlags |= CH_SYNC_TIMER; }
        if (finalPan != c.pan) { c.pan = finalPan; c.statusFlags |= CH_SYNC_PAN; }
    }
}

void ARM7HLE::NitroReportStatus()
{
    if (SndSharedMem == 0) return;
    u16 chanMask = 0;
    for (int i = 0; i < 16; i++)
        if (NitroIsChannelPlaying(i)) chanMask |= 1u << i;
    u16 capMask = 0;
    if (NitroIsCapturePlaying(0)) capMask |= 1;
    if (NitroIsCapturePlaying(1)) capMask |= 2;
    Write16(SndSharedMem + 0x08, chanMask);
    Write16(SndSharedMem + 0x0A, capMask);
}

u16 ARM7HLE::NitroUpdateCounter()
{
    SndCounter = SndCounter * 0x19660Du + 0x3C6EF35Fu;
    return (u16)(SndCounter >> 16);
}

void ARM7HLE::NitroProcess(bool tick)
{
    NitroUpdateHardwareChannels();
#ifdef __vita__
    VitaDiag::stage.store(5, std::memory_order_relaxed); // sound commands
#endif
    NitroProcessCmds();
#ifdef __vita__
    VitaDiag::stage.store(6, std::memory_order_relaxed); // sound sequences
#endif
    NitroProcessSeqs(tick);
#ifdef __vita__
    VitaDiag::stage.store(7, std::memory_order_relaxed); // sound channels
#endif
    NitroUpdateChannels(tick);
    NitroReportStatus();
    NitroUpdateCounter();
}

}
