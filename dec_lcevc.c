/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / LCEVC decoder filter, based on V-Nova's
 *  LCEVCdec (https://github.com/v-novaltd/LCEVCdec, BSD-3-Clause-Clear,
 *  no patent licence) for the enhancement and on libavcodec (LGPL-2.1) for
 *  the base layer.
 *
 *  LCEVC (MPEG-5 Part 2, ISO/IEC 23094-2) is an enhancement layer: a base
 *  picture, coded by another codec at a lower resolution, is upscaled and
 *  corrected by residuals the LCEVC stream carries. Here the base is H.264 or
 *  HEVC and the LCEVC data travels inside it, in SEI messages (ITU-T T.35
 *  registered user data) or LCEVC NAL units, so a file looks like a plain
 *  AVC/HEVC one.
 *
 *  The filter is therefore a link of the chain on the AVC or HEVC pid that a
 *  demuxer gives (isobmff for MP4): it decodes the base itself, applies the
 *  enhancement and outputs the full-resolution picture. A player that
 *  ignores LCEVC shows the base; this one shows the enhanced picture.
 *
 *  The output is 8-bit Y'CbCr 4:2:0 for the encoder that ends the video
 *  path: deeper samples are rounded, 4:2:2 and 4:4:4 chroma averaged.
 *
 *  The decoding itself is in lcevc_decode.c, which knows nothing of GPAC.
 */

#include <gpac/filters.h>
#include <gpac/constants.h>
#include <string.h>

#include "lcevc_decode.h"

typedef struct
{
	GF_FilterPid *ipid, *opid;
	lcv_ctx *dec;
	int codec;
	u32 width, height;   /* announced on the output pid */
	u32 frame_dur;
	s64 delay;           /* the input pid's composition delay, usually <= 0 */
	u32 nb_in, nb_out, nb_enhanced;
	Bool eos;
} GF_LcevcDecCtx;

static void set_geometry(GF_LcevcDecCtx *ctx, u32 w, u32 h)
{
	ctx->width = w;
	ctx->height = h;
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_WIDTH, &PROP_UINT(w));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_HEIGHT, &PROP_UINT(h));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE, &PROP_UINT(w));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE_UV, &PROP_UINT((w + 1) / 2));
}

static GF_Err lcevcdec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	const GF_PropertyValue *p, *dsi;
	u32 codecid, w, h;
	GF_LcevcDecCtx *ctx = (GF_LcevcDecCtx *)gf_filter_get_udta(filter);

	if (is_remove)
	{
		if (ctx->opid)
		{
			gf_filter_pid_remove(ctx->opid);
			ctx->opid = NULL;
		}
		ctx->ipid = NULL;
		lcv_close(ctx->dec);
		ctx->dec = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;

	p = gf_filter_pid_get_property(pid, GF_PROP_PID_CODECID);
	codecid = p ? p->value.uint : 0;
	ctx->codec = (codecid == GF_CODECID_HEVC) ? LCV_HEVC : LCV_H264;
	p = gf_filter_pid_get_property(pid, GF_PROP_PID_WIDTH);
	w = p ? p->value.uint : 0;
	p = gf_filter_pid_get_property(pid, GF_PROP_PID_HEIGHT);
	h = p ? p->value.uint : 0;
	if (!w || !h)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[LCEVCDec] The pid carries no picture size\n"));
		return GF_NOT_SUPPORTED;
	}

	/* a new decoder configuration means a new decoder */
	lcv_close(ctx->dec);
	dsi = gf_filter_pid_get_property(pid, GF_PROP_PID_DECODER_CONFIG);
	ctx->dec = lcv_open(ctx->codec, (dsi && dsi->value.data.size) ? dsi->value.data.ptr : NULL,
	                    (dsi && dsi->value.data.size) ? dsi->value.data.size : 0);
	if (!ctx->dec)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[LCEVCDec] Cannot open the decoder (NAL units must have 4-byte lengths)\n"));
		return GF_NOT_SUPPORTED;
	}
	ctx->ipid = pid;

	if (!ctx->opid)
		ctx->opid = gf_filter_pid_new(filter);
	gf_filter_pid_copy_properties(ctx->opid, pid);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_YUV));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DECODER_CONFIG, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PROFILE_LEVEL, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_BITRATE, NULL);
	/* Pictures leave in presentation order with presentation times: the
	 * base's reordering delay (an edit list in MP4) does not apply to them.
	 * Kept, it shifted the whole output one picture early once the encoder
	 * and muxer had restamped it, and the first picture was cut. */
	p = gf_filter_pid_get_property(pid, GF_PROP_PID_DELAY);
	ctx->delay = p ? p->value.longsint : 0;
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DELAY, NULL);
	/* The enhanced size is in the LCEVC data, which only comes with the
	 * packets, after the graph is resolved on these properties - GPAC resolves
	 * it at configure time, before any data flows. Announce the common case,
	 * 2D upscaling by two; the first
	 * picture corrects it before any packet leaves if the stream differs. */
	set_geometry(ctx, w * 2, h * 2);
	return GF_OK;
}

static GF_Err send_frames(GF_LcevcDecCtx *ctx)
{
	lcv_frame f;
	int r;
	while ((r = lcv_receive(ctx->dec, &f)) == 1)
	{
		GF_FilterPacket *dst;
		u8 *out;
		u32 size;
		if (f.width != ctx->width || f.height != ctx->height)
		{
			GF_LOG(GF_LOG_INFO, GF_LOG_CODEC, ("[LCEVCDec] %ux%u base, %ux%u output, %u-bit\n", f.base_width, f.base_height, f.width, f.height, f.bit_depth));
			set_geometry(ctx, f.width, f.height);
		}
		size = f.width * f.height + 2 * ((f.width + 1) / 2) * ((f.height + 1) / 2);
		dst = gf_filter_pck_new_alloc(ctx->opid, size, &out);
		if (!dst)
			return GF_OUT_OF_MEM;
		lcv_frame_to_yuv420p8(&f, out);
		/* LCEVCdec works on the input timestamps (unique, in decoding
		 * terms); the output carries presentation times */
		gf_filter_pck_set_cts(dst, ((s64)f.pts + ctx->delay > 0) ? (u64)((s64)f.pts + ctx->delay) : 0);
		if (ctx->frame_dur)
			gf_filter_pck_set_duration(dst, ctx->frame_dur);
		gf_filter_pck_set_sap(dst, GF_FILTER_SAP_1);
		lcv_frame_done(ctx->dec);
		gf_filter_pck_send(dst);
		ctx->nb_out++;
		if (f.enhanced)
			ctx->nb_enhanced++;
	}
	if (r < 0)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[LCEVCDec] Failed to decode a picture\n"));
		return GF_NON_COMPLIANT_BITSTREAM;
	}
	return GF_OK;
}

static GF_Err lcevcdec_process(GF_Filter *filter)
{
	GF_FilterPacket *pck;
	const u8 *data;
	u32 size;
	int r;
	GF_Err e;
	GF_LcevcDecCtx *ctx = (GF_LcevcDecCtx *)gf_filter_get_udta(filter);

	if (!ctx->dec)
		return GF_NOT_SUPPORTED;

	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (gf_filter_pid_is_eos(ctx->ipid))
		{
			if (!ctx->eos)
			{
				ctx->eos = GF_TRUE;
				lcv_send(ctx->dec, NULL, 0, 0);
				e = send_frames(ctx);
				GF_LOG(GF_LOG_INFO, GF_LOG_CODEC, ("[LCEVCDec] %u access units, %u pictures, %u enhanced\n", ctx->nb_in, ctx->nb_out, ctx->nb_enhanced));
				if (e)
					return e;
			}
			gf_filter_pid_set_eos(ctx->opid);
			return GF_EOS;
		}
		return GF_OK;
	}
	ctx->eos = GF_FALSE;
	data = gf_filter_pck_get_data(pck, &size);
	if (gf_filter_pck_get_duration(pck))
		ctx->frame_dur = gf_filter_pck_get_duration(pck);
	if (!data || !size)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OK;
	}

	/* -2: LCEVCdec holds as many frames as it may, take the finished ones first */
	r = lcv_send(ctx->dec, data, size, gf_filter_pck_get_cts(pck));
	if (r == -2)
	{
		e = send_frames(ctx);
		if (e)
			return e;
		r = lcv_send(ctx->dec, data, size, gf_filter_pck_get_cts(pck));
		if (r == -2)
			return GF_OK; /* keep the packet, try again on the next call */
	}
	gf_filter_pid_drop_packet(ctx->ipid);
	ctx->nb_in++;
	if (r < 0)
		GF_LOG(GF_LOG_WARNING, GF_LOG_CODEC, ("[LCEVCDec] Access unit %u could not be decoded\n", ctx->nb_in));
	return send_frames(ctx);
}

static void lcevcdec_finalize(GF_Filter *filter)
{
	GF_LcevcDecCtx *ctx = (GF_LcevcDecCtx *)gf_filter_get_udta(filter);
	lcv_close(ctx->dec);
	ctx->dec = NULL;
}

static const GF_FilterCapability LcevcDecCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_AVC),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_HEVC),
		CAP_BOOL(GF_CAPS_INPUT_EXCLUDED, GF_PROP_PID_TILE_BASE, GF_TRUE),
		CAP_BOOL(GF_CAPS_INPUT_EXCLUDED, GF_PROP_PID_UNFRAMED, GF_TRUE),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister LcevcDecoderRegister = {
	.name = "lcevcdec",
	GF_FS_SET_DESCRIPTION("LCEVC decoder")
		GF_FS_SET_HELP("This filter decodes LCEVC (MPEG-5 Part 2, ISO/IEC 23094-2) carried in H.264 or HEVC streams - in SEI messages or LCEVC NAL units - through V-Nova's LCEVCdec, the base layer being decoded with libavcodec. The output is the enhanced picture, as 8-bit Y'CbCr 4:2:0. A stream without LCEVC data comes out as its base picture.")
			.private_size = sizeof(GF_LcevcDecCtx),
	SETCAPS(LcevcDecCaps),
	.configure_pid = lcevcdec_configure_pid,
	.process = lcevcdec_process,
	.finalize = lcevcdec_finalize,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE lcevcdec_register(GF_FilterSession *session)
{
	return &LcevcDecoderRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_lcevcdec(void) {
    gf_filter_auto_register("lcevcdec", lcevcdec_register);
}
