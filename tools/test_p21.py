#!/usr/bin/env python3
"""P21 验收：真实 QEMU + AC'97，把 PCM 输出录成 WAV 并检查。

流程：
  1. 用 -device AC97,audiodev=snd0 + -audiodev wav,id=snd0,path=audio-out.wav
     启动 UMDos；等待串口出现 [kernel] login ready；
  2. 通过 QMP 正常 quit（让 QEMU 把 WAV 头写完整），而不是 kill；
  3. 解析 audio-out.wav：声道/采样率/时长/峰值/RMS/非零样本/有声区间；
  4. 再跑一次“没有 AC'97”的启动，确认静默回退且系统照常到登录界面；
  5. 生成波形图 shots/p21-audio-waveform.png 和串口日志 shots/p21-serial.txt。

默认启动介质顺序 floppy -> iso -> hdd：QEMU 10.2 在真软盘启动时有已知的
VBE 早期失败（loader 打印 "VBE: no linear framebuffer"，与本驱动无关），
所以先多试几次任务书里的软盘命令，不行再用同一镜像的 ISO/HDD 取得证据。

用法：python tools/test_p21.py [--media auto|floppy|iso|hdd]
退出码 0 = PASS。
"""
import argparse
import math
import os
import struct
import subprocess
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qemu_smoke as qs  # noqa: E402  （复用 QMP 客户端 / QEMU 查找）

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHOTS = os.path.join(ROOT, "shots")
QEMU = qs.find_qemu(None)
TAG = open(os.path.join(ROOT, "VERSION"), encoding="utf-8").read().strip()
FLOPPY = os.path.join(ROOT, "UMDos %s floppy.img" % TAG)
HDD = os.path.join(ROOT, "UMDos %s hdd.img" % TAG)
ISO = os.path.join(ROOT, "UMDos %s.iso" % TAG)
SERIAL = "S"
FALLBACK_SERIAL = "S-noaudio.txt"
WAV = "audio-out.wav"

MEDIA = {
    "floppy": (["-drive", "format=raw,file=%s,if=floppy" % FLOPPY, "-boot", "a"], FLOPPY),
    "iso": (["-cdrom", ISO, "-boot", "d"], ISO),
    "hdd": (["-drive", "format=raw,file=%s,if=ide" % HDD, "-boot", "c"], HDD),
}


def log(msg=""):
    print(msg, flush=True)


def read_serial(path):
    try:
        with open(path, "rb") as f:
            return f.read().decode("latin1", "replace")
    except OSError:
        return ""


def wait_for(serial_path, markers, fatal, timeout):
    deadline = time.time() + timeout
    text = ""
    while time.time() < deadline:
        text = read_serial(serial_path)
        for m in markers:
            if m in text:
                return text, None
        for f in fatal:
            if f in text:
                return text, f
        time.sleep(0.12)
    return text, "timeout"


def qmp_quit(port):
    try:
        qmp = qs.Qmp(port)
        qmp.quit()
        qmp.close()
    except Exception as e:
        log("  (QMP quit warning: %s)" % e)


def boot_once(media, with_audio, timeout=30):
    """启动一次 QEMU；返回 (ok, serial_text, wav_path, qemu_cmd, reason)。"""
    extra, image = MEDIA[media]
    serial_path = os.path.join(ROOT, SERIAL if with_audio else FALLBACK_SERIAL)
    wav_path = os.path.join(ROOT, WAV) if with_audio else None
    for p in (serial_path, wav_path):
        if p and os.path.exists(p):
            os.remove(p)

    qmp_port = qs.free_port()
    cmd = ([QEMU, "-m", "512M"] + extra +
           ["-display", "none", "-serial", "file:" + serial_path,
            "-monitor", "none", "-no-reboot",
            "-qmp", "tcp:127.0.0.1:%d,server,nowait" % qmp_port])
    if with_audio:
        cmd += ["-device", "AC97,audiodev=snd0",
                "-audiodev", "wav,id=snd0,path=%s" % wav_path]
    log("  $ " + " ".join('"%s"' % c if " " in c else c for c in cmd))

    p = subprocess.Popen(cmd, cwd=ROOT, stdout=subprocess.DEVNULL,
                         stderr=subprocess.DEVNULL)
    text = ""
    reason = None
    try:
        time.sleep(0.4)
        if p.poll() is not None:
            return False, "", wav_path, cmd, "QEMU exited immediately"
        text, reason = wait_for(
            serial_path,
            ["[kernel] login ready", "[kernel] login ok, desktop"],
            ["PANIC", "exc vec=", "no linear framebuffer"],
            timeout)
        time.sleep(1.0)
        text = read_serial(serial_path)
        if "[kernel] login ready" not in text and "[kernel] login ok, desktop" not in text:
            return False, text, wav_path, cmd, reason or "login screen not reached"
        qmp_quit(qmp_port)
        try:
            p.wait(timeout=6)
        except Exception:
            p.kill()
            p.wait(timeout=3)
        return True, text, wav_path, cmd, None
    finally:
        if p.poll() is None:
            try:
                p.kill()
            except Exception:
                pass
            try:
                p.wait(timeout=3)
            except Exception:
                pass


def boot_with_retry(media, with_audio, attempts, timeout=30):
    last = (False, "", None, None, "no attempt")
    for i in range(1, attempts + 1):
        ok, text, wav, cmd, reason = boot_once(media, with_audio, timeout)
        if ok:
            return ok, text, wav, cmd
        last = (ok, text, wav, cmd, reason)
        log("  retry %d/%d (%s, %s)" % (i, attempts, media, reason))
        time.sleep(0.5)
    return last[0], last[1], last[2], last[3]


def boot_auto(with_audio, media_order, attempts):
    for media in media_order:
        if media not in MEDIA:
            raise SystemExit("unknown media %r" % media)
        if not os.path.exists(MEDIA[media][1]):
            log("  skip %s (missing image)" % media)
            continue
        ok, text, wav, cmd = boot_with_retry(
            media, with_audio, attempts.get(media, 1))
        if ok:
            return media, ok, text, wav, cmd
    return None, False, "", None, None


def load_pcm(path):
    """读取 QEMU 录制的 WAV。

    QEMU 10.2 的 wav 后端在 wav_fini_out() 里才回填 RIFF/data 长度；QMP quit
    不会 unrealize AC'97 设备，所以文件头里的长度一直是 0（见 QEMU
    audio/wavaudio.c）。这里直接按 fmt chunk 的参数解析，data 长度用文件
    实际大小补齐，不修改 QEMU 原始文件。
    """
    raw = open(path, "rb").read()
    if len(raw) < 44 or raw[:4] != b"RIFF" or raw[8:12] != b"WAVE":
        raise SystemExit("%s: not a RIFF/WAVE file" % path)
    pos = 12
    fmt = None
    data = None
    data_off = 0
    while pos + 8 <= len(raw):
        cid = raw[pos:pos + 4]
        sz = struct.unpack_from("<I", raw, pos + 4)[0]
        body = pos + 8
        if cid == b"fmt " and sz >= 16:
            fmt = struct.unpack_from("<HHIIHH", raw, body)
        elif cid == b"data":
            data_off = body
            if sz == 0 or body + sz > len(raw):
                data = raw[body:]
            else:
                data = raw[body:body + sz]
            break
        pos = body + sz + (sz & 1)
    if fmt is None or data is None:
        raise SystemExit("%s: fmt/data chunk missing" % path)
    fmt_tag, nch, rate, byterate, block_align, bits = fmt
    if fmt_tag != 1 or bits != 16 or nch not in (1, 2):
        raise SystemExit("unsupported WAV: tag=%d bits=%d ch=%d" % (fmt_tag, bits, nch))
    if data_off == 0 or data_off + len(data) != len(raw):
        raise SystemExit("unexpected WAV layout")
    return {
        "channels": nch, "width": bits // 8, "rate": rate,
        "data": data, "raw": raw, "data_off": data_off,
        "declared_data": struct.unpack_from("<I", raw, data_off - 4)[0],
    }


def finalize_wav(src, dst):
    """给 QEMU 的流式 WAV 回填 RIFF/data 长度，便于播放器直接打开。"""
    info = load_pcm(src)
    raw = bytearray(info["raw"])
    struct.pack_into("<I", raw, 4, len(info["data"]) + 36)
    struct.pack_into("<I", raw, info["data_off"] - 4, len(info["data"]))
    with open(dst, "wb") as f:
        f.write(raw)
    return dst


def analyze_wav(path):
    info = load_pcm(path)
    nch = info["channels"]
    rate = info["rate"]
    data = info["data"]
    n = len(data) // 2
    samples = struct.unpack("<%dh" % n, data[:n * 2])
    peak = max((abs(s) for s in samples), default=0)
    rms = math.sqrt(sum(s * s for s in samples) / float(n)) if n else 0.0
    nonzero = sum(1 for s in samples if s)
    active = [i for i, s in enumerate(samples) if abs(s) > 300]
    active_sec = 0.0
    active_start = active_end = 0.0
    if active:
        active_start = active[0] / float(rate * nch)
        active_end = active[-1] / float(rate * nch)
        active_sec = active_end - active_start
    frames = n // nch
    return {
        "channels": nch, "width": info["width"], "rate": rate, "frames": frames,
        "duration": len(data) / float(rate * nch * info["width"]) if rate else 0.0,
        "peak": peak, "rms": rms, "nonzero": nonzero, "samples": n,
        "active_start": active_start, "active_end": active_end,
        "active_sec": active_sec, "declared_data": info["declared_data"],
        "file_bytes": len(info["raw"]),
    }


def save_waveform(path, wav_path):
    from PIL import Image, ImageDraw
    info = load_pcm(wav_path)
    nch = info["channels"]
    rate = info["rate"]
    data = info["data"]
    n = len(data) // 2
    samples = struct.unpack("<%dh" % n, data[:n * 2])
    frames = n // nch
    width, height = 1200, 300
    img = Image.new("RGB", (width, height), (18, 20, 28))
    d = ImageDraw.Draw(img)
    d.line((0, height // 2, width, height // 2), fill=(50, 56, 70))
    step = max(1, frames // width)
    for x in range(width):
        a = x * step * nch
        b = min(n, (x + 1) * step * nch)
        if a >= n:
            break
        seg = samples[a:b]
        lo, hi = min(seg), max(seg)
        y0 = int(height / 2 - hi / 32768.0 * (height / 2 - 8))
        y1 = int(height / 2 - lo / 32768.0 * (height / 2 - 8))
        d.line((x, y0, x, y1), fill=(90, 200, 255))
    sec = frames / float(rate) if rate else 0
    for s in range(0, int(sec) + 1):
        x = int(s / sec * width) if sec else 0
        d.line((x, 0, x, 8), fill=(160, 160, 160))
    d.text((8, 8), "P21 AC97 output  %.2fs  %d Hz  %d ch" % (sec, rate, nch),
           fill=(230, 230, 230))
    os.makedirs(os.path.dirname(path), exist_ok=True)
    img.save(path)
    return path


def main():
    ap = argparse.ArgumentParser(description="P21 AC'97 QEMU acceptance")
    ap.add_argument("--media", default="auto",
                    choices=["auto", "floppy", "iso", "hdd"],
                    help="boot media (auto = floppy -> iso -> hdd)")
    ap.add_argument("--floppy-attempts", type=int, default=8,
                    help="floppy attempts before falling back (VBE flake)")
    ap.add_argument("--attempts", type=int, default=2,
                    help="attempts for iso/hdd")
    args = ap.parse_args()

    os.makedirs(SHOTS, exist_ok=True)
    log("QEMU:   " + (QEMU or "(not found)"))
    log("VERSION:" + TAG)
    if not QEMU:
        log("RESULT: FAIL (qemu-system-x86_64 not found)")
        return 1

    if args.media == "auto":
        order = ["floppy", "iso", "hdd"]
        attempts = {"floppy": args.floppy_attempts, "iso": args.attempts,
                    "hdd": args.attempts}
    else:
        order = [args.media]
        attempts = {args.media: max(args.floppy_attempts, args.attempts)}

    ok = True

    log("")
    log("== 1) AC'97 录音启动 ==")
    media, good, serial, wav, cmd = boot_auto(True, order, attempts)
    if not good:
        log("RESULT: FAIL (boot with AC'97 on %s)" % order)
        return 1
    log("  boot media: %s" % media)
    with open(os.path.join(SHOTS, "p21-serial.txt"), "w", encoding="utf-8") as f:
        f.write(serial)
    cmdstr = " ".join('"%s"' % c if " " in c else c for c in cmd)
    with open(os.path.join(SHOTS, "p21-qemu-command.txt"), "w", encoding="utf-8") as f:
        f.write(cmdstr + "\n")

    need = ["[audio] ac97 ready, 48kHz stereo",
            "[audio] tone played",
            "ring3: audio_write ok",
            "[kernel] login ready"]
    for m in need:
        hit = m in serial
        log("  [%s] serial contains %r" % ("OK" if hit else "FAIL", m))
        ok &= hit
    if "[audio] wav file: /system/chime.wav" in serial:
        log("  [OK] /system/chime.wav 经 UMDFS 读取并由 RIFF 解析器播放")
    else:
        log("  [WARN] 没有从 FS 播放 WAV（可能退回了合成音）")
    audio_lines = [ln.strip() for ln in serial.splitlines() if "[audio]" in ln]
    log("  serial [audio] lines:")
    for ln in audio_lines:
        log("    " + ln)

    info = analyze_wav(wav)
    log("  WAV: %s (%d bytes, RIFF data-size field=%d; QMP quit 不 unrealize "
        "设备，QEMU 不回填长度)" % (
            os.path.basename(wav), info["file_bytes"], info["declared_data"]))
    log("    channels=%d width=%d rate=%d frames=%d duration=%.3fs" % (
        info["channels"], info["width"], info["rate"], info["frames"], info["duration"]))
    log("    samples=%d peak=%d rms=%.1f nonzero=%d" % (
        info["samples"], info["peak"], info["rms"], info["nonzero"]))
    log("    audible region: %.3fs .. %.3fs (%.3fs)" % (
        info["active_start"], info["active_end"], info["active_sec"]))
    playable = finalize_wav(wav, os.path.join(ROOT, "audio-out-playable.wav"))
    log("    playable copy (sizes patched, PCM untouched): %s" % playable)
    checks = {
        "duration >= 0.4s": info["duration"] >= 0.4,
        "peak > 1000": info["peak"] > 1000,
        "nonzero samples > 10%": info["nonzero"] > info["samples"] * 0.1,
        "audible region >= 0.5s": info["active_sec"] >= 0.5,
    }
    for name, passed in checks.items():
        log("  [%s] wav %s" % ("OK" if passed else "FAIL", name))
        ok &= passed

    plot = save_waveform(os.path.join(SHOTS, "p21-audio-waveform.png"), wav)
    log("  waveform: " + plot)

    log("")
    log("== 2) 无音频设备静默回退 ==")
    # 回退与介质无关；ISO/HDD 更稳定，避免把 VBE flake 误判成音频问题
    fb_order = ["iso", "hdd"] if args.media == "auto" else [args.media]
    media2, good2, serial2, _wav2, _cmd2 = boot_auto(
        False, fb_order, {m: args.attempts for m in fb_order})
    if not good2:
        log("RESULT: FAIL (boot without AC'97)")
        return 1
    log("  boot media: %s" % media2)
    with open(os.path.join(SHOTS, "p21-serial-noaudio.txt"), "w", encoding="utf-8") as f:
        f.write(serial2)
    for m in ["[audio] no AC'97 codec, silent fallback",
              "ring3: audio_write -> no audio device (silent fallback)",
              "[kernel] login ready"]:
        hit = m in serial2
        log("  [%s] serial contains %r" % ("OK" if hit else "FAIL", m))
        ok &= hit
    log("  [OK] 无设备时启动到登录界面" if "[kernel] login ready" in serial2 else "  [FAIL] 未到登录界面")
    for ln in [l.strip() for l in serial2.splitlines() if "[audio]" in l]:
        log("    " + ln)

    log("")
    log("RESULT: %s" % ("PASS" if ok else "FAIL"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
