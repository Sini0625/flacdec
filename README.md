# flacdec

一个玩具级的 FLAC 解码器，单文件 C 实现。

## 支持范围
- 立体声（2 声道）
- 16-bit / 24-bit
- 原生 FLAC（不支持 Ogg FLAC）
- 需要 StreamInfo 中 total_samples != 0

## 构建
gcc -O2 -o flacdec flacdec.c

## 用法
./flacdec input.flac > output.pcm

输出为原始 PCM（小端、交错立体声），可用 ffplay 播放：
ffplay -f s16le -ar 44100 -ac 2 output.pcm
# 24-bit 用 -f s24le

## 限制
- 不校验 CRC
- 不支持单声道/多声道、8/12/20-bit
- 不支持流式（total_samples=0）文件
- 错误处理直接 exit(1)
