/* audio.c - P21：最小 Intel AC'97（82801AA）PCM 输出驱动
 *
 * 硬件模型（QEMU 的 -device AC97 与真实 ICH 都兼容）：
 *   BAR0 = NAM（mixer，I/O）  BAR1 = NABM（bus master，I/O）
 *   PCM Out 的 bus master 寄存器在 NABM 0x10..0x1B：
 *     0x10 PO_BDBAR(32) / 0x15 PO_LVI(8) / 0x16 PO_SR(16) / 0x1B PO_CR(8)
 *   BDL 描述符 8 字节：u32 物理地址 / u16 长度（16-bit 采样数）/ u16 标志
 *
 * 播放流程：mixer 复位 -> 解除静音/唤醒 -> VRA 设置采样率 ->
 *           把 PCM 拷进内核 DMA 缓冲 -> 填 BDL -> 启动 RPBM -> 轮询 DCH。
 * 没有 AC'97 时 audio_init() 只打一行 fallback 日志，所有 API 返回 -1，
 * 不阻塞启动（unicorn 模拟器即走这条路径）。
 *
 * 时间基准：TSC（rdtsc）。syscall 路径里 vfs_lock() 会关中断，PIT tick
 * 不再前进，所以 DMA 超时不能用 pit_ticks()。TSC 在启动时用 PIT 校准，
 * 校准失败则按 3GHz 估算。
 */
#include "audio.h"
#include "pci.h"
#include "io.h"
#include "mem.h"
#include "vfs.h"
#include "dev.h"
#include "irq.h"

/* ---------------- AC'97 寄存器 ---------------- */
#define NAM_RESET            0x00
#define NAM_MASTER_VOLUME    0x02
#define NAM_PCM_OUT_VOLUME   0x18
#define NAM_POWERDOWN        0x26
#define NAM_EXT_AUDIO_ID     0x28
#define NAM_EXT_AUDIO_CTRL   0x2A
#define NAM_PCM_FRONT_RATE   0x2C
#define NAM_PCM_SURR_RATE    0x2E
#define NAM_VENDOR_ID1       0x7C
#define NAM_VENDOR_ID2       0x7E

#define PO_BDBAR  0x10
#define PO_LVI    0x15
#define PO_SR     0x16
#define PO_CR     0x1B

#define CR_RPBM   0x01
#define CR_RR     0x02

#define SR_DCH    0x01
#define SR_LVBCI  0x04
#define SR_BCIS   0x08
#define SR_FIFOE  0x10
#define SR_CLEAR  (SR_LVBCI | SR_BCIS | SR_FIFOE)

/* ---------------- DMA / 缓冲 ---------------- */
#define AC97_CHUNK      32768u                  /* 每个 BDL 描述符 32 KiB */
#define AC97_BD_COUNT   8u
#define AC97_DMA_BYTES  (AC97_CHUNK * AC97_BD_COUNT)   /* 256 KiB */

typedef struct {
    u32 addr;
    u16 samples;                /* 16-bit 采样（word）数 */
    u16 flags;                  /* bit15 IOC, bit14 BUP */
} __attribute__((packed)) ac97_bd_t;

static u16 g_nam, g_nabm;
static int g_ready;
static u32 g_rate = 48000;
static u8 *g_dma;
static ac97_bd_t *g_bdl;
static u32 g_tsc_per_ms;
static u64 g_played;
static dev_t g_audio_dev;

/* 64 点正弦表，幅度 0.333（三音和弦叠加后约 1/3 满幅） */
static const i16 g_sin64[64] = {
       0,  1070,  2131,  3170,  4179,  5148,  6068,  6928,
    7722,  8442,  9081,  9632, 10090, 10451, 10711, 10869,
   10921, 10869, 10711, 10451, 10090,  9632,  9081,  8442,
    7722,  6928,  6068,  5148,  4179,  3170,  2131,  1070,
       0, -1070, -2131, -3170, -4179, -5148, -6068, -6928,
   -7722, -8442, -9081, -9632,-10090,-10451,-10711,-10869,
  -10921,-10869,-10711,-10451,-10090, -9632, -9081, -8442,
   -7722, -6928, -6068, -5148, -4179, -3170, -2131, -1070
};

/* ---------------- 日志 ---------------- */
static void log_num(const char *label, u64 v, int base)
{
    char b[24];
    serial_puts("[audio] ");
    serial_puts(label);
    itou(v, b, base, 0);
    serial_puts(b);
}

static void log_dec_nl(const char *label, u64 v)
{
    log_num(label, v, 10);
    serial_puts("\n");
}

/* ---------------- 低层访问 ---------------- */
static void delay_loops(u32 n)
{
    for (volatile u32 i = 0; i < n; i++)
        ;
}

static void mixer_write(u16 reg, u16 val) { outw((u16)(g_nam + reg), val); }
static u16  mixer_read(u16 reg) { return inw((u16)(g_nam + reg)); }
static void nabm_write(u16 reg, u8 val) { outb((u16)(g_nabm + reg), val); }

static int heap_dma_ok(const void *p, u64 n)
{
    u64 a = (u64)p, hb = mem_heap_base(), he = hb + mem_heap_size();
    return p && a >= hb && a + n <= he;
}

/* TSC 校准：用 PIT 的 10ms tick 量 30ms。 */
static u32 calibrate_tsc(void)
{
    u32 t0 = pit_ticks();
    u64 c0 = rdtsc();
    u32 spins = 0;
    while ((pit_ticks() - t0) < 3 && spins < 40000000u)
        spins++;
    u64 dt = rdtsc() - c0;
    u32 ticks = pit_ticks() - t0;
    if (!ticks) return 0;
    u64 per = dt / ticks;               /* 每 10ms */
    if (per > 0xFFFFFFFFull) return 0;
    return (u32)(per / 10);             /* 每 ms */
}

/* ---------------- 采样率 / 播放 ---------------- */
static int ac97_set_rate(u32 rate)
{
    if (rate < 8000 || rate > 48000) return -1;   /* AC'97 rate 寄存器为 16 位 */
    if (rate == g_rate) return 0;
    /* VRA（Variable Rate Audio）：Ext Audio ID bit0，QEMU 与 ICH 均支持 */
    u16 ext = mixer_read(NAM_EXT_AUDIO_ID);
    if (!(ext & 0x0001)) return -1;
    u16 ctrl = mixer_read(NAM_EXT_AUDIO_CTRL);
    if (!(ctrl & 0x0001)) mixer_write(NAM_EXT_AUDIO_CTRL, (u16)(ctrl | 0x0001));
    mixer_write(NAM_PCM_FRONT_RATE, (u16)rate);
    mixer_write(NAM_PCM_SURR_RATE, (u16)rate);
    g_rate = rate;
    return 0;
}

/* g_dma 里已有 bytes 字节 S16 立体声 PCM；启动一次 DMA 并等待完成。
 * bytes 必须 <= AC97_DMA_BYTES 且为 4 的倍数。 */
static int ac97_kick(u32 bytes, u32 rate)
{
    if (!g_ready || !bytes || (bytes & 3u) || bytes > AC97_DMA_BYTES) return -1;
    if (ac97_set_rate(rate) != 0) return -1;

    u32 n = (bytes + AC97_CHUNK - 1) / AC97_CHUNK;
    if (n > AC97_BD_COUNT) return -1;
    for (u32 i = 0; i < n; i++) {
        u32 off = i * AC97_CHUNK;
        u32 len = bytes - off;
        if (len > AC97_CHUNK) len = AC97_CHUNK;
        g_bdl[i].addr = (u32)(u64)(g_dma + off);
        g_bdl[i].samples = (u16)(len >> 1);
        g_bdl[i].flags = 0;
    }

    /* 复位 bus master 寄存器，再装载 BDL / LVI，最后 RPBM=1 */
    nabm_write(PO_CR, CR_RR);
    delay_loops(2000);
    nabm_write(PO_CR, 0);
    outw((u16)(g_nabm + PO_SR), SR_CLEAR);
    outl((u16)(g_nabm + PO_BDBAR), (u32)(u64)g_bdl);
    nabm_write(PO_LVI, (u8)(n - 1));
    nabm_write(PO_CR, CR_RPBM);

    u64 per_ms = g_tsc_per_ms ? g_tsc_per_ms : 3000000ull;
    u64 limit = per_ms * 10000ull;             /* 10s 上限，避免 DMA 卡死拖住启动 */
    u64 t0 = rdtsc();
    int done = 0;
    while ((rdtsc() - t0) < limit) {
        if (inw((u16)(g_nabm + PO_SR)) & SR_DCH) {
            done = 1;
            break;
        }
    }
    nabm_write(PO_CR, 0);
    outw((u16)(g_nabm + PO_SR), SR_CLEAR);
    if (!done) {
        serial_puts("[audio] dma timeout\n");
        return -2;
    }
    g_played += bytes;
    return 0;
}

/* 播放任意长度的原始 PCM（S16 立体声），按 256 KiB 分块。 */
int audio_write_pcm(const void *data, u32 len)
{
    if (!g_ready) return -1;
    if (!data || !len) return 0;
    if (len > (4u * 1024u * 1024u)) return -1;
    len &= ~3u;                                 /* 只接受完整立体声帧 */
    u32 done = 0;
    while (done < len) {
        u32 n = len - done;
        if (n > AC97_DMA_BYTES) n = AC97_DMA_BYTES;
        n &= ~3u;
        if (!n) break;
        memcpy(g_dma, (const u8 *)data + done, n);
        if (ac97_kick(n, 48000) != 0) return -1;
        done += n;
    }
    return (int)done;
}

/* ---------------- 内核合成提示音 ---------------- */
static u32 phase_step(u32 freq)
{
    return (u32)(((u64)freq << 32) / 48000ull);
}

/* 三音和弦（f2/f3 为 0 时只发单音），带 15ms 起音 / 30ms 收尾包络。 */
static void tone_render(u8 *dst, u32 frames, u32 f1, u32 f2, u32 f3)
{
    u32 s1 = phase_step(f1), s2 = phase_step(f2), s3 = phase_step(f3);
    u32 p1 = 0, p2 = 0, p3 = 0;
    i16 *out = (i16 *)dst;
    for (u32 i = 0; i < frames; i++) {
        i32 v = ((i32)g_sin64[(p1 >> 26) & 63] +
                 (i32)g_sin64[(p2 >> 26) & 63] +
                 (i32)g_sin64[(p3 >> 26) & 63]) / 3;
        u32 env = 1024;
        if (i < 720) env = i * 1024u / 720u;             /* 15ms */
        u32 tail = frames - i;
        if (tail < 1440) env = env * tail / 1440u;       /* 30ms */
        v = v * (i32)env / 1024;
        out[2 * i] = (i16)v;
        out[2 * i + 1] = (i16)v;
        p1 += s1;
        p2 += s2;
        p3 += s3;
    }
}

int audio_play_tone(u32 ms)
{
    if (!g_ready) return -1;
    if (!ms) ms = 500;
    if (ms > 1000) ms = 1000;
    u32 frames = 48000u * ms / 1000u;
    u32 bytes = frames * 4u;
    if (bytes > AC97_DMA_BYTES) bytes = AC97_DMA_BYTES;
    tone_render(g_dma, bytes / 4u, 440, 554, 659);       /* A4 / C#5 / E5 */
    return ac97_kick(bytes, 48000);
}

/* ---------------- 最小 WAV（RIFF/WAVE）解析 ---------------- */
static u16 le16(const u8 *p)
{
    return (u16)((u16)p[0] | ((u16)p[1] << 8));
}

static u32 le32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

int audio_play_wav(const void *data, u32 len)
{
    if (!g_ready) return -1;
    if (!data || len < 12) return -2;
    const u8 *p = (const u8 *)data;
    if (memcmp(p, "RIFF", 4) != 0 || memcmp(p + 8, "WAVE", 4) != 0) return -2;

    u32 pos = 12;
    u16 fmt = 0, ch = 0, bits = 0;
    u32 rate = 0;
    const u8 *pcm = 0;
    u32 pcm_len = 0;
    while (pos + 8 <= len) {
        const u8 *id = p + pos;
        u32 sz = le32(p + pos + 4);
        pos += 8;
        if (sz > len - pos) sz = len - pos;             /* 容忍截断的尾部 chunk */
        if (memcmp(id, "fmt ", 4) == 0 && sz >= 16) {
            fmt = le16(p + pos);
            ch = le16(p + pos + 2);
            rate = le32(p + pos + 4);
            bits = le16(p + pos + 14);
        } else if (memcmp(id, "data", 4) == 0) {
            pcm = p + pos;
            pcm_len = sz;
        }
        pos += sz + (sz & 1u);
    }
    if (!pcm || !pcm_len) return -3;
    if (fmt != 1 || bits != 16 || (ch != 1 && ch != 2)) return -3;
    if (rate < 8000 || rate > 48000) return -3;
    if (pcm_len & 1u) pcm_len--;

    log_dec_nl("wav: data bytes=", pcm_len);
    log_dec_nl("wav: rate=", rate);
    log_dec_nl("wav: channels=", ch);
    log_dec_nl("wav: bits=", bits);
    {
        u32 ms = (u32)((u64)pcm_len * 1000ull / ((u64)rate * ch * 2ull));
        log_dec_nl("wav: duration ms=", ms);
    }

    if (ch == 2) {
        /* 直接分块搬运，源数据只读 */
        const u8 *src = pcm;
        u32 done = 0;
        while (done < pcm_len) {
            u32 n = pcm_len - done;
            if (n > AC97_DMA_BYTES) n = AC97_DMA_BYTES;
            n &= ~3u;
            if (!n) break;
            memcpy(g_dma, src + done, n);
            if (ac97_kick(n, rate) != 0) return -4;
            done += n;
        }
    } else {
        /* 单声道 -> 立体声（复制到左右声道），按 256 KiB 分块 */
        u32 frame_bytes = 2;
        u32 frames_done = 0;
        u32 frames = pcm_len / frame_bytes;
        while (frames_done < frames) {
            u32 nf = frames - frames_done;
            u32 cap = AC97_DMA_BYTES / 4u;
            if (nf > cap) nf = cap;
            i16 *dst = (i16 *)g_dma;
            const i16 *src = (const i16 *)(pcm + (u64)frames_done * 2u);
            for (u32 i = 0; i < nf; i++) {
                dst[2 * i] = src[i];
                dst[2 * i + 1] = src[i];
            }
            if (ac97_kick(nf * 4u, rate) != 0) return -4;
            frames_done += nf;
        }
    }
    return 0;
}

int audio_play_wav_file(const char *path)
{
    if (!g_ready) return -1;
    int fd = vfs_open(path, VFS_O_RDONLY);
    if (fd < 0) return -1;
    int size = vfs_size(fd);
    if (size <= 0 || size > (int)AC97_DMA_BYTES) {
        vfs_close(fd);
        return -1;
    }
    u8 *buf = (u8 *)kmalloc((u64)size);
    if (!buf) {
        vfs_close(fd);
        return -1;
    }
    int n = vfs_read(fd, buf, (u32)size);
    vfs_close(fd);
    if (n != size) {
        kfree(buf);
        return -1;
    }
    serial_puts("[audio] wav file: ");
    serial_puts(path);
    serial_puts("\n");
    log_dec_nl("wav file bytes=", (u64)size);
    int rc = audio_play_wav(buf, (u32)n);
    kfree(buf);
    return rc;
}

int audio_boot_chime(void)
{
    if (!g_ready) return -1;
    if (audio_play_wav_file("/system/chime.wav") == 0) {
        serial_puts("[audio] tone played (wav)\n");
        return 0;
    }
    if (audio_play_tone(500) == 0) {
        serial_puts("[audio] tone played (sine A4/C#5/E5)\n");
        return 0;
    }
    serial_puts("[audio] tone failed\n");
    return -1;
}

/* ---------------- 设备注册 / 初始化 ---------------- */
static int audio_dev_write(dev_t *d, const void *buf, u32 len)
{
    int n = audio_write_pcm(buf, len);
    if (n > 0) d->tx += (u64)n;
    return n;
}

int audio_present(void) { return g_ready; }
u32 audio_rate(void) { return g_rate; }
u64 audio_played_bytes(void) { return g_played; }

int audio_init(void)
{
    if (g_ready) return 0;

    pci_dev_t dev;
    if (pci_find_audio(&dev) != 0) {
        serial_puts("[audio] no AC'97 codec, silent fallback\n");
        return -1;
    }

    u32 bar0 = dev.bars[0], bar1 = dev.bars[1];
    if (!(bar0 & 1u) || !(bar1 & 1u)) {
        serial_puts("[audio] AC'97 BAR is not I/O space, silent fallback\n");
        return -1;
    }
    g_nam = (u16)(bar0 & ~3u);
    g_nabm = (u16)(bar1 & ~3u);

    serial_puts("[audio] ac97 pci ");
    {
        char b[8];
        itou(dev.bus, b, 10, 0); serial_puts(b); serial_puts(":");
        itou(dev.dev, b, 10, 0); serial_puts(b); serial_puts(".");
        itou(dev.func, b, 10, 0); serial_puts(b);
        serial_puts(" id=");
        itou(dev.vendor, b, 16, 4); serial_puts(b); serial_puts(":");
        itou(dev.device, b, 16, 4); serial_puts(b);
        serial_puts(" nam=0x");
        itou(g_nam, b, 16, 4); serial_puts(b);
        serial_puts(" nabm=0x");
        itou(g_nabm, b, 16, 4); serial_puts(b);
        serial_puts("\n");
    }

    pci_enable(dev.bus, dev.dev, dev.func);       /* I/O + bus master */

    /* 1) 复位 codec，等它稳定 */
    mixer_write(NAM_RESET, 0x0000);
    delay_loops(200000);

    /* 2) 静态寄存器：主音量 / PCM 输出音量拉满，清 powerdown */
    mixer_write(NAM_MASTER_VOLUME, 0x0000);
    mixer_write(NAM_PCM_OUT_VOLUME, 0x0000);
    mixer_write(NAM_POWERDOWN, 0x0000);

    /* 3) VRA 打开后设 48kHz（前置 DAC + 环绕 DAC 都写，部分 codec 只认其中之一） */
    u16 ext = mixer_read(NAM_EXT_AUDIO_ID);
    if (ext & 0x0001) {
        u16 ctrl = mixer_read(NAM_EXT_AUDIO_CTRL);
        mixer_write(NAM_EXT_AUDIO_CTRL, (u16)(ctrl | 0x0001));
    }
    mixer_write(NAM_PCM_FRONT_RATE, 48000);
    mixer_write(NAM_PCM_SURR_RATE, 48000);
    g_rate = 48000;

    /* 4) bus master 复位 */
    nabm_write(PO_CR, CR_RR);
    delay_loops(2000);
    nabm_write(PO_CR, 0);
    outw((u16)(g_nabm + PO_SR), SR_CLEAR);

    /* 5) DMA 缓冲：内核堆是连续的 1MB 物理内存，身份映射可直接给总线地址 */
    g_dma = (u8 *)kmalloc(AC97_DMA_BYTES);
    g_bdl = (ac97_bd_t *)kmalloc(sizeof(ac97_bd_t) * AC97_BD_COUNT);
    if (!heap_dma_ok(g_dma, AC97_DMA_BYTES) ||
        !heap_dma_ok(g_bdl, sizeof(ac97_bd_t) * AC97_BD_COUNT)) {
        serial_puts("[audio] dma buffer not in contiguous heap, silent fallback\n");
        if (g_dma) kfree(g_dma);
        if (g_bdl) kfree(g_bdl);
        g_dma = 0;
        g_bdl = 0;
        return -1;
    }
    for (u32 i = 0; i < AC97_BD_COUNT; i++) {
        g_bdl[i].addr = 0;
        g_bdl[i].samples = 0;
        g_bdl[i].flags = 0;
    }
    g_tsc_per_ms = calibrate_tsc();

    u16 vid = mixer_read(NAM_VENDOR_ID1);
    u16 did = mixer_read(NAM_VENDOR_ID2);
    if (vid != 0xFFFF || did != 0xFFFF) {
        serial_puts("[audio] codec vendor=0x");
        char b[8];
        itou(vid, b, 16, 4); serial_puts(b);
        serial_puts(" device=0x");
        itou(did, b, 16, 4); serial_puts(b);
        serial_puts("\n");
    }

    g_ready = 1;
    g_played = 0;

    strcpy_s(g_audio_dev.name, sizeof(g_audio_dev.name), "audio");
    g_audio_dev.type = DEV_CHAR;
    g_audio_dev.write = audio_dev_write;
    dev_register(&g_audio_dev);

    serial_puts("[audio] ac97 ready, 48kHz stereo\n");
    return 0;
}
