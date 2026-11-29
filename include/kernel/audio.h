/* audio.h - P21：AC'97 PCM 输出与 audio_write */
#ifndef AUDIO_H
#define AUDIO_H

#include "types.h"

int  audio_init(void);              /* 探测 AC'97 并初始化，0=可用，-1=无设备/失败 */
int  audio_present(void);           /* 有可用的 AC'97 输出 */
u32  audio_rate(void);              /* 当前采样率（Hz） */
int  audio_play_tone(u32 ms);       /* 用内核合成音播放提示音（48kHz stereo） */
int  audio_write_pcm(const void *data, u32 len); /* 原始 PCM：S16 / 立体声 / 当前采样率 */
int  audio_play_wav(const void *data, u32 len);  /* 最小 RIFF/WAVE 解析后播放 */
int  audio_play_wav_file(const char *path);      /* 从 UMDFS 读 WAV 并播放 */
int  audio_boot_chime(void);        /* 启动提示音：优先 FS 里的 WAV，失败则合成音 */
u64  audio_played_bytes(void);

#endif
