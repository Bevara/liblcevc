/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / LCEVC decoder filter, based on V-Nova's
 *  LCEVCdec (https://github.com/v-novaltd/LCEVCdec, BSD-3-Clause-Clear,
 *  no patent licence).
 *
 *  LCEVC (MPEG-5 Part 2, ISO/IEC 23094-2) is an enhancement layer: a base
 *  picture, coded by another codec at a lower resolution, is upscaled and
 *  corrected by residuals the LCEVC stream carries. Here the base is H.264 or
 *  HEVC and the LCEVC data travels inside it, in SEI messages (ITU-T T.35
 *  registered user data) or LCEVC NAL units, so a file looks like a plain
 *  AVC/HEVC one, and a player that ignores LCEVC shows the base.
 *
 *  The base is not decoded here:
 *
 *      H.264 or HEVC -> lcevcdec -> enhanced pictures
 *                        ^   :
 *      a decoder of the  |   :  (access units without their LCEVC data,
 *      base, whichever   |   :   by memory)
 *                     <- lcevcbase
 *
 *  A filter cannot be fed by its own outputs, so there are two: lcevcdec takes
 *  the stream, and loads lcevcbase, a source without input that sends the base.
 *
 *  lcevcdec only takes the pids that the demultiplexer marks as carrying LCEVC,
 *  with the property 'LCEV' (isobmff does): any other video goes to its decoder
 *  directly, and this module is not even loaded.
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

/* on the pid of the base, and on its pictures when they come back */
#define PID_BASE GF_4CC('L', 'C', 'V', 'B')
/* asks the decoder for the pictures as they are coded */
#define PID_NATIVE GF_4CC('N', 'A', 'T', 'V')
#define PID_LCEVC GF_4CC('L', 'C', 'E', 'V')

/* access units of the base that wait to be sent */
#define MAX_UNITS 4

typedef struct
{
	u8 *data;
	u32 size, alloc;
	u64 cts, dts;
	u32 duration;
	GF_FilterSAPType sap;
} BaseUnit;

typedef struct
{
	GF_FilterPid *ipid, *opid;
	GF_FilterPid *decoded; /* the pictures of the base */
	GF_Filter *base_filter;
	GF_FilterPid *coded;   /* output of base_filter */
	BaseUnit unit[MAX_UNITS]; /* in a circle */
	u32 first_unit, nb_units;
	Bool base_changed;	   /* its properties are to be sent again */
	Bool base_ended, base_eos_sent, no_decoder;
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

typedef struct
{
	GF_LcevcDecCtx *dec;
	GF_Filter *dec_filter;
} GF_LcevcBaseCtx;

/* ------------------------------------------------------- the base goes out */

static GF_Err lcevcbase_process(GF_Filter *filter)
{
	GF_LcevcDecCtx *dec = ((GF_LcevcBaseCtx *)gf_filter_get_udta(filter))->dec;
	/* called again by lcevcdec */
	if (!dec || !dec->ipid)
		return GF_EOS;
	if (dec->base_changed)
	{
		dec->base_changed = GF_FALSE;
		if (!dec->coded)
			dec->coded = gf_filter_pid_new(filter);
		if (!dec->coded)
			return GF_OUT_OF_MEM;
		gf_filter_pid_copy_properties(dec->coded, dec->ipid);
		gf_filter_pid_set_property(dec->coded, GF_PROP_PID_ID, &PROP_UINT(1));
		gf_filter_pid_set_property(dec->coded, PID_LCEVC, NULL);
		gf_filter_pid_set_property(dec->coded, PID_BASE, &PROP_UINT(1));
		gf_filter_pid_set_property(dec->coded, PID_NATIVE, &PROP_UINT(1));
	}
	while (dec->nb_units)
	{
		BaseUnit *unit = &dec->unit[dec->first_unit];
		GF_FilterPacket *dst;
		GF_Err e;
		u8 *out;
		dst = gf_filter_pck_new_alloc(dec->coded, unit->size, &out);
		if (!dst)
			return GF_OUT_OF_MEM;
		memcpy(out, unit->data, unit->size);
		gf_filter_pck_set_cts(dst, unit->cts);
		gf_filter_pck_set_dts(dst, unit->dts);
		gf_filter_pck_set_duration(dst, unit->duration);
		gf_filter_pck_set_sap(dst, unit->sap);
		gf_filter_pck_set_framing(dst, GF_TRUE, GF_TRUE);
		dec->first_unit = (dec->first_unit + 1) % MAX_UNITS;
		dec->nb_units--;
		/* pending: the decoder is not there yet, the session keeps the packet */
		e = gf_filter_pck_send(dst);
		if (e && (e != GF_PENDING_PACKET))
			return e;
	}
	if (dec->base_ended && !dec->base_eos_sent)
	{
		dec->base_eos_sent = GF_TRUE;
		gf_filter_pid_set_eos(dec->coded);
	}
	return dec->base_eos_sent ? GF_EOS : GF_OK;
}

static void lcevcbase_finalize(GF_Filter *filter)
{
	GF_LcevcDecCtx *dec = ((GF_LcevcBaseCtx *)gf_filter_get_udta(filter))->dec;
	if (dec)
	{
		dec->base_filter = NULL;
		dec->coded = NULL;
	}
}

static GF_Err lcevcdec_load_base(GF_Filter *filter, GF_LcevcDecCtx *ctx)
{
	GF_Err e = GF_OK;
	GF_LcevcBaseCtx *base;
	if (ctx->base_filter)
	{
		gf_filter_post_process_task(ctx->base_filter);
		return GF_OK;
	}
	/* RSID: its pid only goes to a filter that asks for it, this one */
	ctx->base_filter = gf_filter_connect_source(filter, "lcevcbase:RSID", NULL, GF_FALSE, &e);
	if (!ctx->base_filter)
		return e ? e : GF_FILTER_NOT_FOUND;
	base = (GF_LcevcBaseCtx *)gf_filter_get_udta(ctx->base_filter);
	base->dec = ctx;
	base->dec_filter = filter;
	return gf_filter_set_source(filter, ctx->base_filter, NULL);
}

/* ----------------------------------------------------------------- lcevcdec */

static GF_Err lcevcdec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	const GF_PropertyValue *p, *dsi;
	u32 codecid, w, h;
	GF_LcevcDecCtx *ctx = (GF_LcevcDecCtx *)gf_filter_get_udta(filter);

	if (is_remove)
	{
		if (pid == ctx->decoded)
		{
			ctx->decoded = NULL;
			ctx->no_decoder = GF_TRUE;
			return GF_OK;
		}
		if (pid != ctx->ipid)
			return GF_OK;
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

	/* the pictures of the base */
	if (gf_filter_pid_get_property(pid, PID_BASE))
	{
		ctx->decoded = pid;
		ctx->no_decoder = GF_FALSE;
		gf_filter_pid_set_framing_mode(pid, GF_TRUE);
		return GF_OK;
	}
	if (ctx->ipid && (ctx->ipid != pid))
		return GF_REQUIRES_NEW_INSTANCE;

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
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);
	ctx->nb_units = 0;
	ctx->base_changed = GF_TRUE;

	if (!ctx->opid)
		ctx->opid = gf_filter_pid_new(filter);
	gf_filter_pid_copy_properties(ctx->opid, pid);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_YUV));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DECODER_CONFIG, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PROFILE_LEVEL, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_BITRATE, NULL);
	gf_filter_pid_set_property(ctx->opid, PID_LCEVC, NULL);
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
	return lcevcdec_load_base(filter, ctx);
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

/* A picture of the base for LCEVCdec. 0, LCV_AGAIN or <0. */
static int take_picture(GF_LcevcDecCtx *ctx, GF_FilterPacket *pck)
{
	const GF_PropertyValue *p;
	lcv_base in;
	u32 size, rows, bytes;
	const u8 *data = gf_filter_pck_get_data(pck, &size);
	memset(&in, 0, sizeof(in));
	p = gf_filter_pid_get_property(ctx->decoded, GF_PROP_PID_PIXFMT);
	switch (p ? p->value.uint : 0)
	{
	case GF_PIXEL_YUV: in.chroma = 1; in.depth = 8; break;
	case GF_PIXEL_YUV_10: in.chroma = 1; in.depth = 10; break;
	case GF_PIXEL_YUV422: in.chroma = 2; in.depth = 8; break;
	case GF_PIXEL_YUV422_10: in.chroma = 2; in.depth = 10; break;
	case GF_PIXEL_YUV444: in.chroma = 3; in.depth = 8; break;
	case GF_PIXEL_YUV444_10: in.chroma = 3; in.depth = 10; break;
	default: return -1;
	}
	bytes = (in.depth > 8) ? 2 : 1;
	p = gf_filter_pid_get_property(ctx->decoded, GF_PROP_PID_WIDTH);
	in.width = p ? p->value.uint : 0;
	p = gf_filter_pid_get_property(ctx->decoded, GF_PROP_PID_HEIGHT);
	in.height = p ? p->value.uint : 0;
	p = gf_filter_pid_get_property(ctx->decoded, GF_PROP_PID_STRIDE);
	in.stride[0] = p ? p->value.uint : in.width * bytes;
	p = gf_filter_pid_get_property(ctx->decoded, GF_PROP_PID_STRIDE_UV);
	in.stride[1] = in.stride[2] = p ? p->value.uint : (in.chroma == 3) ? in.stride[0] : (in.width + 1) / 2 * bytes;
	rows = (in.chroma == 1) ? (in.height + 1) / 2 : in.height;
	if (!data || !in.width || !in.height || (in.stride[0] < in.width * bytes)
		|| (in.stride[1] < ((in.chroma == 3) ? in.width : (in.width + 1) / 2) * bytes)
		|| ((u64)in.stride[0] * in.height + 2 * (u64)in.stride[1] * rows > size))
		return -1;
	in.plane[0] = data;
	in.plane[1] = data + (size_t)in.stride[0] * in.height;
	in.plane[2] = in.plane[1] + (size_t)in.stride[1] * rows;
	in.pts = gf_filter_pck_get_cts(pck);
	return lcv_send_base(ctx->dec, &in);
}

/* An access unit for the decoder of the base. */
static GF_Err queue_unit(GF_LcevcDecCtx *ctx, GF_FilterPacket *pck, const u8 *data, u32 size)
{
	BaseUnit *unit = &ctx->unit[(ctx->first_unit + ctx->nb_units) % MAX_UNITS];
	if (size > unit->alloc)
	{
		u8 *n = gf_realloc(unit->data, size);
		if (!n)
			return GF_OUT_OF_MEM;
		unit->data = n;
		unit->alloc = size;
	}
	memcpy(unit->data, data, size);
	unit->size = size;
	unit->cts = gf_filter_pck_get_cts(pck);
	unit->dts = gf_filter_pck_get_dts(pck);
	unit->duration = gf_filter_pck_get_duration(pck);
	unit->sap = gf_filter_pck_get_sap(pck);
	ctx->nb_units++;
	return GF_OK;
}

static GF_Err lcevcdec_process(GF_Filter *filter)
{
	GF_FilterPacket *pck;
	GF_LcevcDecCtx *ctx = (GF_LcevcDecCtx *)gf_filter_get_udta(filter);
	GF_Err e;

	if (!ctx->dec)
		return GF_NOT_SUPPORTED;
	if (ctx->no_decoder && !ctx->eos)
	{
		GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[LCEVCDec] No decoder for the base of this video\n"));
		ctx->eos = GF_TRUE;
	}

	/* first what comes back, which makes room */
	while (ctx->decoded && (pck = gf_filter_pid_get_packet(ctx->decoded)))
	{
		int r = take_picture(ctx, pck);
		e = send_frames(ctx);
		if (r == LCV_AGAIN)
			r = take_picture(ctx, pck);
		gf_filter_pid_drop_packet(ctx->decoded);
		if (e)
			return e;
		if (r)
			GF_LOG(GF_LOG_WARNING, GF_LOG_CODEC, ("[LCEVCDec] A picture of the base is lost\n"));
	}

	/* then the stream, no faster than the decoder of the base takes it */
	while ((ctx->nb_units < MAX_UNITS) && !(ctx->coded && gf_filter_pid_would_block(ctx->coded)))
	{
		const u8 *data, *base;
		size_t base_size;
		u32 size;
		int r;
		pck = gf_filter_pid_get_packet(ctx->ipid);
		if (!pck)
		{
			if (gf_filter_pid_is_eos(ctx->ipid) && !ctx->base_ended)
			{
				ctx->base_ended = GF_TRUE;
				if (ctx->base_filter)
					gf_filter_post_process_task(ctx->base_filter);
			}
			break;
		}
		if (ctx->base_ended)
		{
			/* played again */
			ctx->base_ended = ctx->base_eos_sent = ctx->eos = GF_FALSE;
		}
		data = gf_filter_pck_get_data(pck, &size);
		if (gf_filter_pck_get_duration(pck))
			ctx->frame_dur = gf_filter_pck_get_duration(pck);
		if (!data || !size)
		{
			gf_filter_pid_drop_packet(ctx->ipid);
			continue;
		}
		r = lcv_send(ctx->dec, data, size, gf_filter_pck_get_cts(pck), &base, &base_size);
		if (r == LCV_AGAIN)
			break; /* the packet stays, the pictures of the base make room */
		e = r ? GF_OUT_OF_MEM : queue_unit(ctx, pck, base, (u32)base_size);
		gf_filter_pid_drop_packet(ctx->ipid);
		if (e)
			return e;
		ctx->nb_in++;
		if (ctx->base_filter)
			gf_filter_post_process_task(ctx->base_filter);
	}

	if (ctx->base_eos_sent && !ctx->eos && ctx->decoded && gf_filter_pid_is_eos(ctx->decoded))
	{
		ctx->eos = GF_TRUE;
		lcv_flush(ctx->dec);
		e = send_frames(ctx);
		GF_LOG(GF_LOG_INFO, GF_LOG_CODEC, ("[LCEVCDec] %u access units, %u pictures, %u enhanced\n", ctx->nb_in, ctx->nb_out, ctx->nb_enhanced));
		if (e)
			return e;
	}
	if (ctx->eos)
	{
		gf_filter_pid_set_eos(ctx->opid);
		return GF_EOS;
	}
	return GF_OK;
}

static GF_Err lcevcdec_initialize(GF_Filter *filter)
{
	/* the pictures of the base */
	gf_filter_set_max_extra_input_pids(filter, 1);
	return GF_OK;
}

static void lcevcdec_finalize(GF_Filter *filter)
{
	GF_LcevcDecCtx *ctx = (GF_LcevcDecCtx *)gf_filter_get_udta(filter);
	u32 i;
	lcv_close(ctx->dec);
	ctx->dec = NULL;
	for (i = 0; i < MAX_UNITS; i++)
		gf_free(ctx->unit[i].data);
	if (ctx->base_filter)
		((GF_LcevcBaseCtx *)gf_filter_get_udta(ctx->base_filter))->dec = NULL;
}

static const GF_FilterCapability LcevcDecCaps[] =
	{
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_AVC),
		CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, GF_CODECID_HEVC),
		/* what the demultiplexer says of a video that carries LCEVC */
		CAP_BOOL(GF_CAPS_INPUT, GF_4CC('L', 'C', 'E', 'V'), GF_TRUE),
		CAP_BOOL(GF_CAPS_INPUT_EXCLUDED, GF_PROP_PID_TILE_BASE, GF_TRUE),
		CAP_BOOL(GF_CAPS_INPUT_EXCLUDED, GF_PROP_PID_UNFRAMED, GF_TRUE),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
		{0},
		/* the pictures of the base: only once the filter is there, so that no
		 * other video is ever sent through it */
		CAP_UINT(GF_CAPS_INPUT_LOADED_FILTER, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_INPUT_LOADED_FILTER, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

static const GF_FilterCapability LcevcBaseCaps[] =
	{
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_AVC),
		CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_HEVC),
};

GF_FilterRegister LcevcDecoderRegister = {
	.name = "lcevcdec",
	GF_FS_SET_DESCRIPTION("LCEVC decoder")
		GF_FS_SET_HELP("This filter decodes LCEVC (MPEG-5 Part 2, ISO/IEC 23094-2) carried in H.264 or HEVC streams - in SEI messages or LCEVC NAL units - through V-Nova's LCEVCdec. The base goes to a decoder of H.264 or HEVC. The output is the enhanced picture, as 8-bit Y'CbCr 4:2:0.")
			.private_size = sizeof(GF_LcevcDecCtx),
	SETCAPS(LcevcDecCaps),
	.configure_pid = lcevcdec_configure_pid,
	.process = lcevcdec_process,
	.initialize = lcevcdec_initialize,
	.finalize = lcevcdec_finalize,
};

GF_FilterRegister LcevcBaseRegister = {
	.name = "lcevcbase",
	GF_FS_SET_DESCRIPTION("Base of a LCEVC video")
		GF_FS_SET_HELP("This filter is loaded by lcevcdec, and by nothing else: it sends the H.264 or HEVC base of a video, for another filter to decode.")
			.private_size = sizeof(GF_LcevcBaseCtx),
	.flags = GF_FS_REG_EXPLICIT_ONLY,
	SETCAPS(LcevcBaseCaps),
	.process = lcevcbase_process,
	.finalize = lcevcbase_finalize,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE lcevcdec_register(GF_FilterSession *session)
{
	return &LcevcDecoderRegister;
}

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE lcevcbase_register(GF_FilterSession *session)
{
	return &LcevcBaseRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_lcevcdec(void) {
    gf_filter_auto_register("lcevcdec", lcevcdec_register);
    gf_filter_auto_register("lcevcbase", lcevcbase_register);
}
