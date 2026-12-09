/* LCEVC (MPEG-5 Part 2) decoding of an AVC or HEVC stream that carries its
 * enhancement in SEI or LCEVC NAL units: the base is decoded with libavcodec,
 * the enhancement extracted and applied with V-Nova's LCEVCdec.
 *
 * No GPAC type here, so that the file builds natively as well as in the
 * filter (see dec_lcevc.c), and can be checked against LCEVCdec's own
 * reference outputs. */
#ifndef LCEVC_DECODE_H
#define LCEVC_DECODE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
	LCV_H264 = 1,
	LCV_HEVC = 2,
};

typedef struct lcv_ctx lcv_ctx;

typedef struct {
	unsigned width, height;       /* luma size */
	unsigned bit_depth;           /* 8 to 16 */
	unsigned bytes_per_sample;    /* 1 or 2 (little endian) */
	unsigned nb_planes;           /* 1 (grey) or 3 */
	unsigned shift_x, shift_y;    /* chroma subsampling, log2 */
	const uint8_t *plane[3];
	unsigned stride[3];           /* bytes */
	uint64_t pts;
	int enhanced;                 /* 0: base passed through */
	unsigned base_width, base_height;
} lcv_frame;

/* dsi: avcC or hvcC (NAL units 4-byte length prefixed in the samples), or
 * NULL for Annex B samples. */
lcv_ctx *lcv_open(int codec, const uint8_t *dsi, size_t dsi_size);
/* One access unit; data NULL signals the end of the stream. 0 or <0. */
int lcv_send(lcv_ctx *ctx, const uint8_t *data, size_t size, uint64_t pts);
/* 1: a frame, valid until lcv_frame_done(); 0: nothing yet; <0: error. */
int lcv_receive(lcv_ctx *ctx, lcv_frame *frame);
void lcv_frame_done(lcv_ctx *ctx);
/* The frame as 8-bit Y'CbCr 4:2:0 (w*h + 2*ceil(w/2)*ceil(h/2) bytes): deeper
 * samples rounded, 4:2:2 and 4:4:4 chroma averaged, grey given neutral chroma. */
void lcv_frame_to_yuv420p8(const lcv_frame *frame, uint8_t *out);
void lcv_close(lcv_ctx *ctx);

#ifdef __cplusplus
}
#endif
#endif
