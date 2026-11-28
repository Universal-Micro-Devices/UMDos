/* prog.c - 用户态演示程序（P6） */
#include "ulib.h"

static int fmt_ulong(char *buf, u64 v)
{
    char tmp[24];
    int n = 0, k = 0;
    if (!v) tmp[n++] = '0';
    while (v) {
        tmp[n++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (n) buf[k++] = tmp[--n];
    return k;
}

/* P21：用户态生成 250ms / 880Hz 提示音，走 SYS_audio_write。
 * 48kHz、S16、立体声，正好 48000 字节。 */
static const short sin64[64] = {
       0,  1070,  2131,  3170,  4179,  5148,  6068,  6928,
    7722,  8442,  9081,  9632, 10090, 10451, 10711, 10869,
   10921, 10869, 10711, 10451, 10090,  9632,  9081,  8442,
    7722,  6928,  6068,  5148,  4179,  3170,  2131,  1070,
       0, -1070, -2131, -3170, -4179, -5148, -6068, -6928,
   -7722, -8442, -9081, -9632,-10090,-10451,-10711,-10869,
  -10921,-10869,-10711,-10451,-10090, -9632, -9081, -8442,
   -7722, -6928, -6068, -5148, -4179, -3170, -2131, -1070
};

static short tone[24000];          /* 12000 帧 × 2 声道 × 2 字节 */

static void build_tone(void)
{
    u32 phase = 0;
    u32 step = (u32)(((u64)880 << 32) / 48000);
    for (u32 i = 0; i < 12000; i++) {
        int env = 1024;
        if (i < 480) env = (int)(i * 1024u / 480u);              /* 10ms 起音 */
        if (12000u - i < 960) env = env * (int)(12000u - i) / 960; /* 20ms 收尾 */
        short s = (short)((int)sin64[(phase >> 26) & 63] * env / 1024);
        tone[2 * i] = s;
        tone[2 * i + 1] = s;
        phase += step;
    }
}

int main(void)
{
    const char *m1 = "ring3: hello from user mode\n";
    write(1, m1, strlen(m1));

    char buf[64];
    int n = 0;
    const char *pre = "ring3: getpid()=";
    while (*pre) buf[n++] = *pre++;
    n += fmt_ulong(buf + n, (u64)getpid());
    buf[n++] = '\n';
    write(1, buf, (u64)n);

    char *p = (char *)malloc(32);
    if (p) {
        const char *ok = "ring3: malloc ok\n";
        u64 l = strlen(ok);
        for (u64 i = 0; i < l; i++) p[i] = ok[i];
        write(1, p, l);
        free(p);
    }

    build_tone();
    int aw = audio_write(tone, (u64)sizeof(tone));
    if (aw > 0) {
        const char *ok = "ring3: audio_write ok, ";
        write(1, ok, strlen(ok));
        char nb[24];
        int nn = fmt_ulong(nb, (u64)aw);
        nb[nn++] = ' '; nb[nn++] = 'b'; nb[nn++] = 'y';
        nb[nn++] = 't'; nb[nn++] = 'e'; nb[nn++] = 's'; nb[nn++] = '\n';
        write(1, nb, (u64)nn);
    } else {
        const char *no = "ring3: audio_write -> no audio device (silent fallback)\n";
        write(1, no, strlen(no));
    }

    const char *bye = "ring3: exiting\n";
    write(1, bye, strlen(bye));
    return 0;
}
