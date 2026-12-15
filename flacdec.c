/*
 * flacdec - a toy FLAC decoder
 * Copyright (c) 2026 Sini
 * SPDX-License-Identifier: MIT
 */

#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#define MAX_BLOCKSIZE 65536

typedef struct {
    const uint8_t *buf;
    size_t size, pos;
    uint64_t bitbuf;
    int bitcnt;
} BitReader;

static void br_init(BitReader *br, const uint8_t *buf, size_t size, size_t pos) {
    br->buf = buf; br->size = size; br->pos = pos;
    br->bitbuf = 0; br->bitcnt = 0;
}

static uint32_t br_read(BitReader *br, int n) {
    if (n == 0) return 0;
    while (br->bitcnt < n) {
        if (br->pos >= br->size) { fprintf(stderr, "EOF at %zu\n", br->pos); exit(1); }
        br->bitbuf = (br->bitbuf << 8) | br->buf[br->pos++];
        br->bitcnt += 8;
    }
    br->bitcnt -= n;
    uint64_t mask = (1ULL << n) - 1;
    return (uint32_t)((br->bitbuf >> br->bitcnt) & mask);
}

static uint32_t br_read_signed(BitReader *br, int n) {
    if (n == 0) return 0;
    uint32_t v = br_read(br, n);
    if (n < 32 && (v & (1u << (n - 1)))) v |= ~((1u << n) - 1);
    return v;
}

static uint32_t br_unary(BitReader *br) {
    uint32_t z = 0;
    while (br_read(br, 1) == 0) z++;
    return z;
}

static void br_align(BitReader *br) {
    int drop = br->bitcnt & 7;
    if (drop) br_read(br, drop);
}

static uint64_t br_read_utf8(BitReader *br) {
    uint32_t b = br_read(br, 8);
    uint64_t v;
    int extra;
    if ((b & 0x80) == 0) { v = b; extra = 0; }
    else if ((b & 0xE0) == 0xC0) { v = b & 0x1F; extra = 1; }
    else if ((b & 0xF0) == 0xE0) { v = b & 0x0F; extra = 2; }
    else if ((b & 0xF8) == 0xF0) { v = b & 0x07; extra = 3; }
    else if ((b & 0xFC) == 0xF8) { v = b & 0x03; extra = 4; }
    else if ((b & 0xFE) == 0xFC) { v = b & 0x01; extra = 5; }
    else { v = 0; extra = 6; }
    for (int i = 0; i < extra; i++) {
        uint32_t c = br_read(br, 8);
        v = (v << 6) | (c & 0x3F);
    }
    return v;
}

typedef struct {
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bps;
    uint64_t total_samples;
} StreamInfo;

static int parse_streaminfo(const uint8_t *b, StreamInfo *si) {
    uint64_t x = 0;
    for (int i = 10; i < 18; i++) x = (x << 8) | b[i];
    si->sample_rate = (uint32_t)(x >> 44) & 0xFFFFF;
    si->channels    = (uint32_t)(x >> 41) & 0x7;
    si->bps         = (uint32_t)(x >> 36) & 0x1F;
    si->total_samples = x & 0xFFFFFFFFFULL;
    si->channels += 1;
    si->bps += 1;
    return 0;
}

static const uint32_t BS_TABLE[16] = {0,192,576,1152,2304,4608,0,0,256,512,1024,2048,4096,8192,16384,32768};
static const uint32_t SR_TABLE[16] = {0,88200,176400,192000,8000,16000,22050,24000,32000,44100,48000,96000,0,0,0,0};

static uint32_t decode_blocksize(BitReader *br, int code) {
    if (code == 6) return br_read(br, 8) + 1;
    if (code == 7) return br_read(br, 16) + 1;
    return BS_TABLE[code];
}

static uint32_t decode_samplerate(BitReader *br, int code) {
    if (code == 12) return br_read(br, 8) * 1000;
    if (code == 13) return br_read(br, 16);
    if (code == 14) return br_read(br, 16) * 10;
    return SR_TABLE[code];
}

static void decode_residual(BitReader *br, int blocksize, int pred_order, int32_t *out) {
    int method = br_read(br, 2);
    if (method > 1) { fprintf(stderr, "bad residual method %d\n", method); exit(1); }
    int param_bits = (method == 0) ? 4 : 5;
    int escape = (method == 0) ? 15 : 31;
    int partition_order = br_read(br, 4);
    int partitions = 1 << partition_order;
    int psize = blocksize >> partition_order;
    int idx = pred_order;

    for (int p = 0; p < partitions; p++) {
        int param = br_read(br, param_bits);
        int count = (p == 0) ? psize - pred_order : psize;
        if (count < 0) { fprintf(stderr, "bad partition count\n"); exit(1); }
        if (param == escape) {
            int nb = br_read(br, 5);
            if (nb == 0) {
                for (int i = 0; i < count; i++) out[idx++] = 0;
            } else {
                for (int i = 0; i < count; i++) out[idx++] = (int32_t)br_read_signed(br, nb);
            }
        } else {
            for (int i = 0; i < count; i++) {
                uint32_t q = br_unary(br);
                uint32_t r = (param == 0) ? 0 : br_read(br, param);
                int32_t v = (int32_t)((q << param) | r);
                out[idx++] = (v >> 1) ^ -(v & 1);
            }
        }
    }
}

static void decode_subframe(BitReader *br, int blocksize, int bps, int32_t *out) {
    int zero = br_read(br, 1);
    int type = br_read(br, 6);
    int wasted = br_read(br, 1);
    int wbits = 0;
    if (wasted) wbits = br_unary(br) + 1;
    int eff_bps = bps - wbits;

    if (zero != 0) { fprintf(stderr, "bad subframe zero bit\n"); exit(1); }
    if (eff_bps <= 0 || eff_bps > 32) { fprintf(stderr, "bad eff_bps %d\n", eff_bps); exit(1); }

    if (type == 0) {
        int32_t v = (int32_t)br_read_signed(br, eff_bps);
        for (int i = 0; i < blocksize; i++) out[i] = v;
    } else if (type == 1) {
        for (int i = 0; i < blocksize; i++) out[i] = (int32_t)br_read_signed(br, eff_bps);
    } else if (type >= 8 && type <= 12) {
        int order = type - 8;
        for (int i = 0; i < order; i++) out[i] = (int32_t)br_read_signed(br, eff_bps);
        decode_residual(br, blocksize, order, out);
        for (int i = order; i < blocksize; i++) {
            int32_t s = 0;
            switch (order) {
                case 0: s = 0; break;
                case 1: s = out[i-1]; break;
                case 2: s = 2*out[i-1] - out[i-2]; break;
                case 3: s = 3*out[i-1] - 3*out[i-2] + out[i-3]; break;
                case 4: s = 4*out[i-1] - 6*out[i-2] + 4*out[i-3] - out[i-4]; break;
            }
            out[i] += s;
        }
    } else if (type >= 32) {
        int order = (type & 31) + 1;
        for (int i = 0; i < order; i++) out[i] = (int32_t)br_read_signed(br, eff_bps);
        int qlp_prec = br_read(br, 4) + 1;
        int qlp_shift = (int)br_read_signed(br, 5);
        int32_t coef[32];
        for (int i = 0; i < order; i++) coef[i] = (int32_t)br_read_signed(br, qlp_prec);
        decode_residual(br, blocksize, order, out);
        for (int i = order; i < blocksize; i++) {
            int64_t sum = 0;
            for (int j = 0; j < order; j++) sum += (int64_t)coef[j] * out[i-1-j];
            out[i] += (int32_t)(sum >> qlp_shift);
        }
    } else {
        fprintf(stderr, "unsupported subframe type %d\n", type); exit(1);
    }
    if (wbits) for (int i = 0; i < blocksize; i++) out[i] <<= wbits;
}

static void decode_frame(BitReader *br, const StreamInfo *si,
                         uint8_t *pcm, size_t *npcm, int bytes_per_sample,
                         int32_t *ch0, int32_t *ch1) {
    size_t start = br->pos;
    uint32_t sync = br_read(br, 14);
    if (sync != 0x3FFE) { fprintf(stderr, "bad sync %x at pos %zu\n", sync, start); exit(1); }
    br_read(br, 1);
    int blocking = br_read(br, 1);
    int bs_code = br_read(br, 4);
    int sr_code = br_read(br, 4);
    int ch_assign = br_read(br, 4);
    int bps_code = br_read(br, 3);
    br_read(br, 1);

    uint64_t frame_num = br_read_utf8(br);
    (void)blocking; (void)frame_num;

    uint32_t blocksize = decode_blocksize(br, bs_code);
    uint32_t sr = decode_samplerate(br, sr_code);
    (void)sr;
    br_read(br, 8);

    if (ch_assign > 10) { fprintf(stderr, "bad ch_assign %d\n", ch_assign); exit(1); }
    int channels = (ch_assign < 8) ? ch_assign + 1 : 2;
    if (channels != 2) { fprintf(stderr, "only stereo supported, got %d\n", channels); exit(1); }
    if (blocksize == 0 || blocksize > MAX_BLOCKSIZE) { fprintf(stderr, "bad blocksize %u\n", blocksize); exit(1); }

    int bps = (bps_code == 0) ? si->bps : (bps_code == 1 ? 8 : bps_code == 2 ? 12 : bps_code == 4 ? 16 : bps_code == 5 ? 20 : bps_code == 6 ? 24 : si->bps);
    if (bps != si->bps) { fprintf(stderr, "frame bps %d != streaminfo bps %u\n", bps, si->bps); exit(1); }

    int bps0 = bps, bps1 = bps;
    if (ch_assign == 8) bps1 = bps + 1;
    else if (ch_assign == 9) bps0 = bps + 1;
    else if (ch_assign == 10) bps1 = bps + 1;

    decode_subframe(br, blocksize, bps0, ch0);
    decode_subframe(br, blocksize, bps1, ch1);

    if (ch_assign == 8) {
        for (int i = 0; i < (int)blocksize; i++) ch1[i] = ch0[i] - ch1[i];
    } else if (ch_assign == 9) {
        for (int i = 0; i < (int)blocksize; i++) ch0[i] = ch1[i] + ch0[i];
    } else if (ch_assign == 10) {
        for (int i = 0; i < (int)blocksize; i++) {
            int32_t mid = ch0[i], side = ch1[i];
            mid = (mid << 1) | (side & 1);
            ch0[i] = (mid + side) >> 1;
            ch1[i] = (mid - side) >> 1;
        }
    }

    br_align(br);
    br_read(br, 16);

    size_t base = *npcm;
    for (int i = 0; i < (int)blocksize; i++) {
        uint8_t *p = pcm + (base + i) * 2 * bytes_per_sample;
        for (int b = 0; b < bytes_per_sample; b++) {
            p[b] = (uint8_t)(ch0[i] >> (8*b));
            p[bytes_per_sample + b] = (uint8_t)(ch1[i] >> (8*b));
        }
    }
    *npcm += (size_t)blocksize;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s file.flac\n", argv[0]); return 1; }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fopen"); return 1; }
    fseek(f, 0, SEEK_END); size_t sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(sz);
    if (!buf) { fprintf(stderr, "oom file\n"); return 1; }
    if (fread(buf, 1, sz, f) != sz) { fprintf(stderr, "short read\n"); return 1; }
    fclose(f);

    if (sz < 4 || memcmp(buf, "fLaC", 4) != 0) { fprintf(stderr, "not flac\n"); return 1; }

    StreamInfo si = {0};
    size_t pos = 4;
    int last = 0;
    while (!last) {
        if (pos + 4 > sz) { fprintf(stderr, "truncated metadata\n"); return 1; }
        uint8_t hdr = buf[pos]; last = hdr & 0x80; int type = hdr & 0x7F;
        uint32_t len = (buf[pos+1] << 16) | (buf[pos+2] << 8) | buf[pos+3];
        pos += 4;
        if (type == 0 && len >= 34) parse_streaminfo(buf + pos, &si);
        pos += len;
    }
    fprintf(stderr, "sr=%u ch=%u bps=%u total=%llu data_start=%zu\n",
            si.sample_rate, si.channels, si.bps,
            (unsigned long long)si.total_samples, pos);

    if (si.channels != 2 || (si.bps != 16 && si.bps != 24)) {
        fprintf(stderr, "only 16/24-bit stereo supported, got ch=%u bps=%u\n",
                si.channels, si.bps);
        return 1;
    }
    if (si.total_samples == 0) {
        fprintf(stderr, "streaming flac (total_samples=0) not supported\n");
        return 1;
    }

    int bytes_per_sample = si.bps / 8;
    size_t max_pairs = (size_t)si.total_samples;
    uint8_t *pcm = malloc(max_pairs * 2 * bytes_per_sample);
    if (!pcm) { fprintf(stderr, "oom pcm\n"); return 1; }
    size_t npcm = 0;

    int32_t *ch0 = malloc(sizeof(int32_t) * MAX_BLOCKSIZE);
    int32_t *ch1 = malloc(sizeof(int32_t) * MAX_BLOCKSIZE);
    if (!ch0 || !ch1) { free(ch0); free(ch1); free(pcm); fprintf(stderr, "oom ch\n"); return 1; }

    BitReader br; br_init(&br, buf, sz, pos);
    int frames = 0;
    while (br.pos < br.size) {
        if (br.size - br.pos < 2) break;
        decode_frame(&br, &si, pcm, &npcm, bytes_per_sample, ch0, ch1);
        frames++;
        if (frames <= 3 || (frames & 127) == 0)
            fprintf(stderr, "frame %d pos=%zu samples=%zu\n", frames, br.pos, npcm * 2);
    }

    fwrite(pcm, bytes_per_sample, npcm * 2, stdout);
    free(ch0); free(ch1);
    free(pcm); free(buf);
    return 0;
}