#include <pspctrl.h>
#include <pspcrypt.h>
#include <pspkernel.h>
#include <psputils.h>
#include <wolfssl/wolfcrypt/types.h>

#include <stdint.h>
#include <string.h>

static uint32_t g_fallback_state;

static uint32_t mix32(uint32_t x)
{
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}

static uint32_t fallback_word(void)
{
    SceCtrlData pad;
    uint32_t x;

    memset(&pad, 0, sizeof(pad));
    sceCtrlPeekBufferPositive(&pad, 1);

    x = g_fallback_state;
    x ^= sceKernelGetSystemTimeLow();
    x ^= (uint32_t)sceKernelLibcClock();
    x ^= (uint32_t)(uintptr_t)&x;
    x ^= pad.TimeStamp;
    x ^= pad.Buttons << 16;
    x ^= pad.Lx << 8;
    x ^= pad.Ly;
    x = mix32(x);

    g_fallback_state = x + 0x9e3779b9U;
    return x;
}

static void fallback_seed(byte* output, word32 sz)
{
    word32 i = 0;

    if (g_fallback_state == 0) {
        g_fallback_state = mix32(sceKernelGetSystemTimeLow() ^
                                 (uint32_t)sceKernelLibcClock() ^
                                 (uint32_t)(uintptr_t)&output);
    }

    while (i < sz) {
        uint32_t x = fallback_word();
        word32 n = sz - i;

        if (n > sizeof(x)) {
            n = sizeof(x);
        }

        memcpy(output + i, &x, n);
        i += n;
    }
}

int psp_ssh_generate_seed(byte* output, word32 sz)
{
    word32 offset = 0;

    if (output == NULL) {
        return -1;
    }

    while (offset < sz) {
        byte tmp[20];
        word32 n = sz - offset;
        int rc;

        if (n > sizeof(tmp)) {
            n = sizeof(tmp);
        }

        memset(tmp, 0, sizeof(tmp));
        rc = sceUtilsBufferCopyWithRange(NULL, 0, tmp, (int)n, KIRK_CMD_PRNG);
        if (rc < 0) {
            fallback_seed(output + offset, sz - offset);
            return 0;
        }

        memcpy(output + offset, tmp, n);
        offset += n;
    }

    return 0;
}
