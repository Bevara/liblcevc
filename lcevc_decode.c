/* See lcevc_decode.h.
 *
 * The flow is the one of LCEVCdec's sample (src/sample_cpp), run on the
 * caller's thread: LCEVCdec is built without threading, so every call does
 * its work before returning.
 *
 *   - each access unit is scanned for LCEVC data (SEI registered user data or
 *     LCEVC NAL units), which is removed and sent with the AU's timestamp;
 *   - the rest goes to libavcodec, whose pictures, in presentation order, are
 *     sent as base pictures with their own timestamp; LCEVCdec matches the two;
 *   - output pictures are lent to LCEVCdec and come back enhanced. */

#include "lcevc_decode.h"

#include <stdlib.h>
#include <string.h>

#include <LCEVC/extract/extract.h>
#include <LCEVC/lcevc_dec.h>
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>

#define MAX_QUEUED_BASES 32
#define MAX_OUTPUTS 4
#define MAX_ENHANCEMENT (4 * 1024 * 1024)

struct lcv_ctx {
	LCEVC_CodecType codec;
	LCEVC_NALFormat nal_format;
	AVCodecContext *avctx;
	AVPacket *pkt;
	AVFrame *frame;
	LCEVC_DecoderHandle dec;

	uint8_t *au;
	size_t au_alloc;
	uint8_t *enh;

	/* base pictures libavcodec gave that LCEVCdec did not take yet */
	LCEVC_PictureHandle queued[MAX_QUEUED_BASES];
	uint64_t queued_pts[MAX_QUEUED_BASES];
	unsigned nb_queued;

	unsigned nb_outputs;  /* output pictures lent to LCEVCdec */
	int eos;

	LCEVC_PictureHandle current;  /* picture handed out by lcv_receive */
	LCEVC_PictureLockHandle current_lock;
	int has_current;
};

static LCEVC_ColorFormat color_format(enum AVPixelFormat fmt)
{
	switch (fmt) {
	case AV_PIX_FMT_YUV420P: case AV_PIX_FMT_YUVJ420P: return LCEVC_I420_8;
	case AV_PIX_FMT_YUV420P10LE: return LCEVC_I420_10_LE;
	case AV_PIX_FMT_YUV420P12LE: return LCEVC_I420_12_LE;
	case AV_PIX_FMT_YUV420P14LE: return LCEVC_I420_14_LE;
	case AV_PIX_FMT_YUV420P16LE: return LCEVC_I420_16_LE;
	case AV_PIX_FMT_YUV422P: case AV_PIX_FMT_YUVJ422P: return LCEVC_I422_8;
	case AV_PIX_FMT_YUV422P10LE: return LCEVC_I422_10_LE;
	case AV_PIX_FMT_YUV422P12LE: return LCEVC_I422_12_LE;
	case AV_PIX_FMT_YUV444P: case AV_PIX_FMT_YUVJ444P: return LCEVC_I444_8;
	case AV_PIX_FMT_YUV444P10LE: return LCEVC_I444_10_LE;
	case AV_PIX_FMT_YUV444P12LE: return LCEVC_I444_12_LE;
	case AV_PIX_FMT_GRAY8: return LCEVC_GRAY_8;
	case AV_PIX_FMT_GRAY10LE: return LCEVC_GRAY_10_LE;
	case AV_PIX_FMT_GRAY12LE: return LCEVC_GRAY_12_LE;
	default: return LCEVC_ColorFormat_Unknown;
	}
}

/* bit depth, bytes per sample, planes and chroma shifts of a planar format */
static int format_layout(LCEVC_ColorFormat f, unsigned *depth, unsigned *planes, unsigned *sx, unsigned *sy)
{
	unsigned d;
	switch (f % 100) {
	case 1: d = 8; break;
	case 2: d = 10; break;
	case 3: d = 12; break;
	case 4: d = 14; break;
	case 5: d = 16; break;
	default: return -1;
	}
	*depth = d;
	switch (f / 100) {
	case 10: *planes = 3; *sx = 1; *sy = 1; return 0;
	case 12: *planes = 3; *sx = 1; *sy = 0; return 0;
	case 14: *planes = 3; *sx = 0; *sy = 0; return 0;
	case 50: *planes = 1; *sx = 0; *sy = 0; return 0;
	default: return -1;
	}
}

lcv_ctx *lcv_open(int codec, const uint8_t *dsi, size_t dsi_size)
{
	lcv_ctx *ctx = calloc(1, sizeof(*ctx));
	const AVCodec *c;
	if (!ctx) return NULL;

	ctx->codec = codec == LCV_HEVC ? LCEVC_CodecType_H265 : LCEVC_CodecType_H264;
	ctx->nal_format = dsi ? LCEVC_NALFormat_LengthPrefix : LCEVC_NALFormat_AnnexB;
	/* LCEVCdec's extraction reads 4-byte NAL lengths only */
	if (dsi && codec == LCV_H264 && (dsi_size < 5 || (dsi[4] & 3) != 3)) goto fail;
	if (dsi && codec == LCV_HEVC && (dsi_size < 22 || (dsi[21] & 3) != 3)) goto fail;

	c = avcodec_find_decoder(codec == LCV_HEVC ? AV_CODEC_ID_HEVC : AV_CODEC_ID_H264);
	if (!c) goto fail;
	ctx->avctx = avcodec_alloc_context3(c);
	ctx->pkt = av_packet_alloc();
	ctx->frame = av_frame_alloc();
	ctx->enh = malloc(MAX_ENHANCEMENT);
	if (!ctx->avctx || !ctx->pkt || !ctx->frame || !ctx->enh) goto fail;
	if (dsi && dsi_size) {
		ctx->avctx->extradata = av_mallocz(dsi_size + AV_INPUT_BUFFER_PADDING_SIZE);
		if (!ctx->avctx->extradata) goto fail;
		memcpy(ctx->avctx->extradata, dsi, dsi_size);
		ctx->avctx->extradata_size = (int)dsi_size;
	}
	ctx->avctx->thread_count = 1;
	ctx->avctx->pkt_timebase = (AVRational){1, 1};
	if (avcodec_open2(ctx->avctx, c, NULL) < 0) goto fail;

	if (LCEVC_CreateDecoder(&ctx->dec, (LCEVC_AccelContextHandle){0}) != LCEVC_Success) goto fail;
	LCEVC_ConfigureDecoderInt(ctx->dec, "threads", 1);
	if (LCEVC_InitializeDecoder(ctx->dec) != LCEVC_Success) goto fail;
	return ctx;
fail:
	lcv_close(ctx);
	return NULL;
}

/* copy a libavcodec picture into a new LCEVCdec base picture */
static int make_base(lcv_ctx *ctx, const AVFrame *f, LCEVC_PictureHandle *out)
{
	LCEVC_ColorFormat fmt = color_format((enum AVPixelFormat)f->format);
	LCEVC_PictureDesc desc;
	LCEVC_PictureHandle pic;
	LCEVC_PictureLockHandle lock;
	unsigned depth, planes, sx, sy, bps, p, y;

	if (fmt == LCEVC_ColorFormat_Unknown || format_layout(fmt, &depth, &planes, &sx, &sy)) return -1;
	bps = depth > 8 ? 2 : 1;
	if (LCEVC_DefaultPictureDesc(&desc, fmt, (uint32_t)f->width, (uint32_t)f->height) != LCEVC_Success) return -1;
	if (LCEVC_AllocPicture(ctx->dec, &desc, &pic) != LCEVC_Success) return -1;
	if (LCEVC_LockPicture(ctx->dec, pic, LCEVC_Access_Write, &lock) != LCEVC_Success) {
		LCEVC_FreePicture(ctx->dec, pic);
		return -1;
	}
	for (p = 0; p < planes; p++) {
		LCEVC_PicturePlaneDesc pd;
		unsigned w = p ? ((unsigned)f->width + (1u << sx) - 1) >> sx : (unsigned)f->width;
		unsigned h = p ? ((unsigned)f->height + (1u << sy) - 1) >> sy : (unsigned)f->height;
		LCEVC_GetPictureLockPlaneDesc(ctx->dec, lock, p, &pd);
		for (y = 0; y < h; y++)
			memcpy(pd.firstSample + (size_t)y * pd.rowByteStride, f->data[p] + (size_t)y * f->linesize[p], (size_t)w * bps);
	}
	LCEVC_UnlockPicture(ctx->dec, lock);
	*out = pic;
	return 0;
}

/* move pictures between the three parties until nothing moves */
static void pump(lcv_ctx *ctx)
{
	LCEVC_PictureHandle h;
	while (ctx->nb_queued) {
		if (LCEVC_SendDecoderBase(ctx->dec, ctx->queued_pts[0], ctx->queued[0], 1000000, NULL) == LCEVC_Again)
			break;
		ctx->nb_queued--;
		memmove(ctx->queued, ctx->queued + 1, ctx->nb_queued * sizeof(ctx->queued[0]));
		memmove(ctx->queued_pts, ctx->queued_pts + 1, ctx->nb_queued * sizeof(ctx->queued_pts[0]));
	}
	while (LCEVC_ReceiveDecoderBase(ctx->dec, &h) == LCEVC_Success)
		LCEVC_FreePicture(ctx->dec, h);
	while (ctx->nb_outputs < MAX_OUTPUTS) {
		LCEVC_PictureDesc desc;
		LCEVC_PictureHandle pic;
		/* the decoder sets the real description */
		LCEVC_DefaultPictureDesc(&desc, LCEVC_I420_8, 2, 2);
		if (LCEVC_AllocPicture(ctx->dec, &desc, &pic) != LCEVC_Success) break;
		if (LCEVC_SendDecoderPicture(ctx->dec, pic) != LCEVC_Success) {
			LCEVC_FreePicture(ctx->dec, pic);
			break;
		}
		ctx->nb_outputs++;
	}
}

static int drain_base(lcv_ctx *ctx)
{
	for (;;) {
		LCEVC_PictureHandle pic;
		int r = avcodec_receive_frame(ctx->avctx, ctx->frame);
		if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return 0;
		if (r < 0) return r;
		if (ctx->nb_queued == MAX_QUEUED_BASES) pump(ctx);
		if (ctx->nb_queued == MAX_QUEUED_BASES || make_base(ctx, ctx->frame, &pic)) {
			av_frame_unref(ctx->frame);
			return -1;
		}
		ctx->queued[ctx->nb_queued] = pic;
		ctx->queued_pts[ctx->nb_queued] = (uint64_t)ctx->frame->pts;
		ctx->nb_queued++;
		av_frame_unref(ctx->frame);
		pump(ctx);
	}
}

int lcv_send(lcv_ctx *ctx, const uint8_t *data, size_t size, uint64_t pts)
{
	uint32_t enh_size = 0, stripped = (uint32_t)size;
	int r;

	if (!data) {
		if (ctx->eos) return 0;
		ctx->eos = 1;
		avcodec_send_packet(ctx->avctx, NULL);
		r = drain_base(ctx);
		pump(ctx);
		LCEVC_SynchronizeDecoder(ctx->dec, false);
		pump(ctx);
		return r;
	}
	if (size + AV_INPUT_BUFFER_PADDING_SIZE > ctx->au_alloc) {
		uint8_t *n = realloc(ctx->au, size + AV_INPUT_BUFFER_PADDING_SIZE);
		if (!n) return -1;
		ctx->au = n;
		ctx->au_alloc = size + AV_INPUT_BUFFER_PADDING_SIZE;
	}
	memcpy(ctx->au, data, size);
	memset(ctx->au + size, 0, AV_INPUT_BUFFER_PADDING_SIZE);

	/* the LCEVC data leaves the AU before the base decoder sees it */
	if (LCEVC_extractAndRemoveEnhancementFromNAL(ctx->au, (uint32_t)size, ctx->nal_format, ctx->codec, ctx->enh,
	                                             MAX_ENHANCEMENT, &enh_size, NULL, &stripped) == 1 && enh_size) {
		/* LCEVC_Again: only output pictures coming back make room, the
		 * caller has to take them with lcv_receive() and send the AU again */
		if (LCEVC_SendDecoderEnhancementData(ctx->dec, pts, ctx->enh, enh_size) == LCEVC_Again) return -2;
	}

	ctx->pkt->data = ctx->au;
	ctx->pkt->size = (int)stripped;
	ctx->pkt->pts = (int64_t)pts;
	ctx->pkt->dts = AV_NOPTS_VALUE;
	r = avcodec_send_packet(ctx->avctx, ctx->pkt);
	if (r == AVERROR(EAGAIN)) {
		r = drain_base(ctx);
		if (!r) r = avcodec_send_packet(ctx->avctx, ctx->pkt);
	}
	if (r < 0 && r != AVERROR_INVALIDDATA) return r;
	r = drain_base(ctx);
	pump(ctx);
	return r;
}

int lcv_receive(lcv_ctx *ctx, lcv_frame *frame)
{
	LCEVC_PictureHandle pic;
	LCEVC_DecodeInformation info;
	LCEVC_PictureDesc desc;
	unsigned depth, planes, sx, sy, p;
	LCEVC_ReturnCode r;

	if (ctx->has_current) lcv_frame_done(ctx);
	for (;;) {
		pump(ctx);
		r = LCEVC_ReceiveDecoderPicture(ctx->dec, &pic, &info);
		if (r == LCEVC_Again) return 0;
		ctx->nb_outputs--;
		if (r == LCEVC_Success) break;
		/* a picture comes back with an error status too: reclaim it */
		LCEVC_FreePicture(ctx->dec, pic);
		if (r != LCEVC_Flushed && r != LCEVC_Timeout) return -1;
	}
	pump(ctx);

	if (LCEVC_GetPictureDesc(ctx->dec, pic, &desc) != LCEVC_Success
	    || format_layout(desc.colorFormat, &depth, &planes, &sx, &sy)
	    || LCEVC_LockPicture(ctx->dec, pic, LCEVC_Access_Read, &ctx->current_lock) != LCEVC_Success) {
		LCEVC_FreePicture(ctx->dec, pic);
		return -1;
	}
	ctx->current = pic;
	ctx->has_current = 1;

	memset(frame, 0, sizeof(*frame));
	frame->width = desc.width;
	frame->height = desc.height;
	frame->bit_depth = depth;
	frame->bytes_per_sample = depth > 8 ? 2 : 1;
	frame->nb_planes = planes;
	frame->shift_x = sx;
	frame->shift_y = sy;
	for (p = 0; p < planes; p++) {
		LCEVC_PicturePlaneDesc pd;
		LCEVC_GetPictureLockPlaneDesc(ctx->dec, ctx->current_lock, p, &pd);
		frame->plane[p] = pd.firstSample;
		frame->stride[p] = pd.rowByteStride;
	}
	frame->pts = info.timestamp;
	frame->enhanced = info.enhanced;
	frame->base_width = info.baseWidth;
	frame->base_height = info.baseHeight;
	return 1;
}

/* see lcevc_decode.h */
void lcv_frame_to_yuv420p8(const lcv_frame *f, uint8_t *out)
{
	unsigned w = f->width, h = f->height, cw = (w + 1) / 2, ch = (h + 1) / 2;
	unsigned x, y, p;
	unsigned shift = f->bit_depth - 8, round = shift ? 1u << (shift - 1) : 0;
	unsigned max = 255;
	uint8_t *dst = out;

#define SAMPLE(pl, xx, yy) (f->bytes_per_sample == 2 \
	? (unsigned)((const uint16_t *)(f->plane[pl] + (size_t)(yy) * f->stride[pl]))[xx] \
	: (unsigned)(f->plane[pl] + (size_t)(yy) * f->stride[pl])[xx])

	for (y = 0; y < h; y++)
	{
		for (x = 0; x < w; x++)
		{
			unsigned v = (SAMPLE(0, x, y) + round) >> shift;
			*dst++ = (uint8_t)(v > max ? max : v);
		}
	}
	for (p = 1; p < 3; p++)
	{
		/* size of the source chroma plane */
		unsigned sw = (w + (1u << f->shift_x) - 1) >> f->shift_x;
		unsigned sh = (h + (1u << f->shift_y) - 1) >> f->shift_y;
		for (y = 0; y < ch; y++)
		{
			for (x = 0; x < cw; x++)
			{
				unsigned v, sum = 0, n = 0, dx, dy;
				if (f->nb_planes < 3)
				{
					*dst++ = 128;
					continue;
				}
				/* the source samples this 4:2:0 sample covers */
				for (dy = 0; dy < (f->shift_y ? 1u : 2u); dy++)
				{
					unsigned sy = f->shift_y ? y : 2 * y + dy;
					if (sy >= sh)
						continue;
					for (dx = 0; dx < (f->shift_x ? 1u : 2u); dx++)
					{
						unsigned sx = f->shift_x ? x : 2 * x + dx;
						if (sx >= sw)
							continue;
						sum += SAMPLE(p, sx, sy);
						n++;
					}
				}
				if (!n)
				{
					*dst++ = 128;
					continue;
				}
				/* average and depth reduction, rounded once */
				v = (sum + ((n << shift) >> 1)) / (n << shift);
				*dst++ = (uint8_t)(v > max ? max : v);
			}
		}
	}
#undef SAMPLE
}

void lcv_frame_done(lcv_ctx *ctx)
{
	if (!ctx->has_current) return;
	LCEVC_UnlockPicture(ctx->dec, ctx->current_lock);
	LCEVC_FreePicture(ctx->dec, ctx->current);
	ctx->has_current = 0;
}

void lcv_close(lcv_ctx *ctx)
{
	if (!ctx) return;
	if (ctx->dec.hdl) {
		unsigned i;
		lcv_frame_done(ctx);
		for (i = 0; i < ctx->nb_queued; i++) LCEVC_FreePicture(ctx->dec, ctx->queued[i]);
		/* the decoder frees what it still holds */
		LCEVC_DestroyDecoder(ctx->dec);
	}
	avcodec_free_context(&ctx->avctx);
	av_packet_free(&ctx->pkt);
	av_frame_free(&ctx->frame);
	free(ctx->au);
	free(ctx->enh);
	free(ctx);
}
