/*
 *			GPAC - Multimedia Framework C SDK
 *
 *  This file is part of GPAC / APV (Advanced Professional Video) filters: a
 *  reader of raw .apv streams, and the decoder, around OpenAPV.
 *
 *  The decoder also takes the tracks of MP4 and QuickTime files, whose samples are
 *  the same access units. APV has 4:0:0, 4:2:2 and 4:4:4 samples of 10 to 16 bits;
 *  they leave as the 8-bit 4:2:0 that the video encoders take, with their matrix and
 *  range. The alpha channel has no path to the encoders and is dropped, as are
 *  the frames that go with the main one (preview, depth, other views).
 */

#include <emscripten/emscripten.h>
#include <gpac/filters.h>
#include <gpac/constants.h>
#include <string.h>

#define OAPV_STATIC_DEFINE
#include "oapv.h"

/* As MP4 files name it */
#define CODECID_APV GF_4CC('a', 'p', 'v', '1')
#define SIGNATURE GF_4CC('a', 'P', 'v', '1')

static u32 be32(const u8 *p)
{
	return ((u32)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}

static u32 even(int v)
{
	return ((u32)v + 1) & ~1;
}

/* The main frame of an access unit; -1 when there is none */
static int main_frame(const oapv_au_info_t *info)
{
	int i;
	for (i = 0; i < info->num_frms; i++)
		if (info->frm_info[i].pbu_type == OAPV_PBU_TYPE_PRIMARY_FRAME)
			return i;
	return -1;
}

/*
 *	Decoder
 */

typedef struct
{
	GF_FilterPid *ipid, *opid;
	oapvd_t dec;
	oapv_imgb_t *pics[OAPV_MAX_NUM_FRAMES]; /* one per frame of a unit, up to the main one */
	oapv_frm_info_t info;
	u32 width, height; /* of the output: even */
	u32 nb_bad;
} GF_APVDecCtx;

static void picture_free(oapv_imgb_t *pic)
{
	int i;
	if (!pic)
		return;
	for (i = 0; i < pic->np; i++)
		gf_free(pic->baddr[i]);
	gf_free(pic);
}

/* Room for a frame, or the picture given when it already fits it */
static oapv_imgb_t *picture_for(oapv_imgb_t *pic, const oapv_frm_info_t *f)
{
	int i, format = OAPV_CS_GET_FORMAT(f->cs);
	if (pic && pic->cs == f->cs && pic->w[0] == f->w && pic->h[0] == f->h)
		return pic;
	picture_free(pic);
	if (f->w <= 0 || f->h <= 0 || (u64)f->w * f->h > 1 << 27)
		return NULL;
	pic = gf_malloc(sizeof(*pic));
	if (!pic)
		return NULL;
	memset(pic, 0, sizeof(*pic));
	pic->cs = f->cs;
	pic->np = format == OAPV_CF_YCBCR400 ? 1 : format == OAPV_CF_YCBCR4444 ? 4 : 3;
	for (i = 0; i < pic->np; i++)
	{
		pic->w[i] = i && (format == OAPV_CF_YCBCR422 || format == OAPV_CF_YCBCR420) ? (f->w + 1) >> 1 : f->w;
		pic->h[i] = i && format == OAPV_CF_YCBCR420 ? (f->h + 1) >> 1 : f->h;
		/* whole macroblocks */
		pic->aw[i] = (pic->w[i] + OAPV_MB_W - 1) & ~(OAPV_MB_W - 1);
		pic->ah[i] = pic->e[i] = (pic->h[i] + OAPV_MB_H - 1) & ~(OAPV_MB_H - 1);
		pic->s[i] = pic->aw[i] * 2;
		pic->bsize[i] = pic->s[i] * pic->e[i];
		pic->a[i] = pic->baddr[i] = gf_malloc(pic->bsize[i]);
		if (!pic->a[i])
		{
			picture_free(pic);
			return NULL;
		}
		/* what a damaged tile leaves: grey, and not another picture */
		{
			u16 *p = pic->a[i], grey = 1 << (OAPV_CS_GET_BIT_DEPTH(f->cs) - 1);
			int n, count = pic->bsize[i] / 2;
			for (n = 0; n < count; n++)
				p[n] = grey;
		}
	}
	return pic;
}

static void apvdec_set_size(GF_APVDecCtx *ctx, u32 width, u32 height)
{
	/* A picture has whole macroblocks under it: the column or the row that
	 * makes an odd dimension even exists. */
	ctx->width = width;
	ctx->height = height;
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_WIDTH, &PROP_UINT(width));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_HEIGHT, &PROP_UINT(height));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE, &PROP_UINT(width));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STRIDE_UV, &PROP_UINT(width / 2));
}

static GF_Err apvdec_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_APVDecCtx *ctx = gf_filter_get_udta(filter);
	const GF_PropertyValue *w, *h;

	if (is_remove)
	{
		if (ctx->opid)
			gf_filter_pid_remove(ctx->opid);
		ctx->opid = ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;

	ctx->ipid = pid;
	if (!ctx->opid)
		ctx->opid = gf_filter_pid_new(filter);
	if (!ctx->dec)
	{
		oapvd_cdesc_t desc;
		memset(&desc, 0, sizeof(desc));
		/* no pool here: all the tiles are decoded in place */
		desc.threads = 1;
		ctx->dec = oapvd_create(&desc, NULL);
	}
	if (!ctx->opid || !ctx->dec)
		return GF_OUT_OF_MEM;
	memset(&ctx->info, 0, sizeof(ctx->info));

	gf_filter_pid_copy_properties(ctx->opid, pid);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(GF_CODECID_RAW));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PIXFMT, &PROP_UINT(GF_PIXEL_YUV));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DECODER_CONFIG, NULL);
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_BIT_DEPTH_Y, NULL);
	w = gf_filter_pid_get_property(pid, GF_PROP_PID_WIDTH);
	h = gf_filter_pid_get_property(pid, GF_PROP_PID_HEIGHT);
	if (w && h)
		apvdec_set_size(ctx, even(w->value.uint), even(h->value.uint));
	return GF_OK;
}

/* What the frames say, when it changes: it is nearly always on the first */
static void apvdec_new_info(GF_APVDecCtx *ctx, const oapv_frm_info_t *f)
{
	if (even(f->w) != ctx->width || even(f->h) != ctx->height)
		apvdec_set_size(ctx, even(f->w), even(f->h));
	if (f->color_description_present_flag && (!ctx->info.color_description_present_flag || f->matrix_coefficients != ctx->info.matrix_coefficients || f->full_range_flag != ctx->info.full_range_flag || f->color_primaries != ctx->info.color_primaries || f->transfer_characteristics != ctx->info.transfer_characteristics))
	{
		/* same numbering as the properties'; the container comes first */
		if (f->matrix_coefficients != 2 && !gf_filter_pid_get_property(ctx->ipid, GF_PROP_PID_COLR_MX))
			gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_MX, &PROP_UINT(f->matrix_coefficients));
		if (f->color_primaries != 2 && !gf_filter_pid_get_property(ctx->ipid, GF_PROP_PID_COLR_PRIMARIES))
			gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_PRIMARIES, &PROP_UINT(f->color_primaries));
		if (f->transfer_characteristics != 2 && !gf_filter_pid_get_property(ctx->ipid, GF_PROP_PID_COLR_TRANSFER))
			gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_TRANSFER, &PROP_UINT(f->transfer_characteristics));
		if (!gf_filter_pid_get_property(ctx->ipid, GF_PROP_PID_COLR_RANGE))
			gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_COLR_RANGE, &PROP_BOOL(f->full_range_flag ? GF_TRUE : GF_FALSE));
	}
	if (OAPV_CS_GET_FORMAT(f->cs) == OAPV_CF_YCBCR4444 && OAPV_CS_GET_FORMAT(ctx->info.cs) != OAPV_CF_YCBCR4444)
		GF_LOG(GF_LOG_INFO, GF_LOG_CODEC, ("[APVDec] The alpha channel is dropped\n"));
	ctx->info = *f;
}

static GFINLINE u8 to_8_bits(u32 sum, u32 shift)
{
	u32 v = (sum + (1 << (shift - 1))) >> shift;
	return v > 255 ? 255 : (u8)v;
}

static void apvdec_output(const GF_APVDecCtx *ctx, const oapv_imgb_t *pic, u8 *out)
{
	const u16 *plane = pic->a[0];
	u32 x, y, c, w = ctx->width / 2, h = ctx->height / 2, stride = pic->s[0] / 2;
	u32 shift = OAPV_CS_GET_BIT_DEPTH(pic->cs) - 8, format = OAPV_CS_GET_FORMAT(pic->cs);

	for (y = 0; y < ctx->height; y++, plane += stride)
		for (x = 0; x < ctx->width; x++)
			*out++ = to_8_bits(plane[x], shift);

	if (format == OAPV_CF_YCBCR400)
	{
		memset(out, 128, w * h * 2);
		return;
	}
	for (c = 1; c < 3; c++)
	{
		plane = pic->a[c];
		stride = pic->s[c] / 2;
		for (y = 0; y < h; y++)
		{
			const u16 *a = plane + (format == OAPV_CF_YCBCR420 ? y : y * 2) * stride, *b = a + stride;
			if (format == OAPV_CF_YCBCR420)
				for (x = 0; x < w; x++)
					*out++ = to_8_bits(a[x], shift);
			else if (format == OAPV_CF_YCBCR422)
				for (x = 0; x < w; x++)
					*out++ = to_8_bits(a[x] + b[x], shift + 1);
			else /* 4:2:0 colour is level with the even columns */
				for (x = 0; x < w; x++)
				{
					u32 at = x * 2, before = at ? at - 1 : 0;
					*out++ = to_8_bits(a[before] + 2 * a[at] + a[at + 1] + b[before] + 2 * b[at] + b[at + 1], shift + 3);
				}
		}
	}
}

static GF_Err apvdec_process(GF_Filter *filter)
{
	GF_APVDecCtx *ctx = gf_filter_get_udta(filter);
	GF_FilterPacket *pck, *dst;
	oapv_au_info_t info;
	oapv_frms_t frames;
	oapvd_stat_t stat;
	oapv_bitb_t bits;
	const u8 *data;
	u32 size;
	u8 *out;
	int i, best, err;

	if (!ctx->ipid)
		return GF_OK;
	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (gf_filter_pid_is_eos(ctx->ipid))
		{
			if (ctx->nb_bad)
				GF_LOG(GF_LOG_WARNING, GF_LOG_CODEC, ("[APVDec] %u damaged frames\n", ctx->nb_bad));
			ctx->nb_bad = 0;
			gf_filter_pid_set_eos(ctx->opid);
			return GF_EOS;
		}
		return GF_OK;
	}

	data = gf_filter_pck_get_data(pck, &size);
	/* the sample of an MP4 file keeps the size that comes before each unit */
	if (data && size > 8 && be32(data + 4) == SIGNATURE && be32(data) <= size - 4)
	{
		size = be32(data);
		data += 4;
	}
	memset(&info, 0, sizeof(info));
	if (!data || size > 0x7FFFFFFF || OAPV_FAILED(oapvd_info((void *)data, (int)size, &info)) || (best = main_frame(&info)) < 0)
	{
		if (!ctx->nb_bad++)
			GF_LOG(GF_LOG_ERROR, GF_LOG_CODEC, ("[APVDec] Not an APV access unit, or a damaged one\n"));
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OK;
	}

	memset(&frames, 0, sizeof(frames));
	/* the decoder stops, on an error, at the first frame it has no room for */
	frames.num_frms = best + 1;
	for (i = 0; i <= best; i++)
	{
		ctx->pics[i] = picture_for(ctx->pics[i], &info.frm_info[i]);
		if (!ctx->pics[i])
		{
			gf_filter_pid_drop_packet(ctx->ipid);
			return GF_OUT_OF_MEM;
		}
		frames.frm[i].imgb = ctx->pics[i];
	}
	memset(&bits, 0, sizeof(bits));
	bits.addr = (void *)data;
	bits.ssize = bits.bsize = (int)size;
	err = oapvd_decode(ctx->dec, &bits, &frames, NULL, &stat);
	if (OAPV_FAILED(err) && best + 1 == info.num_frms)
		ctx->nb_bad++; /* what could be read is in the picture */

	apvdec_new_info(ctx, &info.frm_info[best]);
	dst = gf_filter_pck_new_alloc(ctx->opid, ctx->width * ctx->height * 3 / 2, &out);
	if (!dst)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_OUT_OF_MEM;
	}
	apvdec_output(ctx, ctx->pics[best], out);
	gf_filter_pck_merge_properties(pck, dst);
	gf_filter_pck_set_sap(dst, GF_FILTER_SAP_1);
	gf_filter_pck_set_dependency_flags(dst, 0);
	gf_filter_pck_send(dst);
	gf_filter_pid_drop_packet(ctx->ipid);
	return GF_OK;
}

static void apvdec_finalize(GF_Filter *filter)
{
	GF_APVDecCtx *ctx = gf_filter_get_udta(filter);
	int i;
	if (ctx->dec)
		oapvd_delete(ctx->dec);
	for (i = 0; i < OAPV_MAX_NUM_FRAMES; i++)
		picture_free(ctx->pics[i]);
}

static const GF_FilterCapability APVDecCaps[] = {
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_CODECID, CODECID_APV),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, GF_CODECID_RAW),
};

GF_FilterRegister APVDecRegister = {
	.name = "apvdec",
	GF_FS_SET_DESCRIPTION("APV (Advanced Professional Video) decoder")
	GF_FS_SET_HELP("This filter decodes APV (Advanced Professional Video, RFC 9924) with OpenAPV, 4:0:0, 4:2:2 or 4:4:4, 10 to 16 bits, to YUV 4:2:0, 8 bits. The alpha channel is dropped.")
	.private_size = sizeof(GF_APVDecCtx),
	SETCAPS(APVDecCaps),
	.configure_pid = apvdec_configure_pid,
	.process = apvdec_process,
	.finalize = apvdec_finalize,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE apvdec_register(GF_FilterSession *session)
{
	return &APVDecRegister;
}

/*
 *	Raw streams: access units, each after its size
 */

typedef struct
{
	GF_Fraction fps;
	GF_FilterPid *ipid, *opid;
	u32 at, count;
	Bool playing;
} GF_APVDmxCtx;

static GF_Err apvdmx_configure_pid(GF_Filter *filter, GF_FilterPid *pid, Bool is_remove)
{
	GF_APVDmxCtx *ctx = gf_filter_get_udta(filter);
	if (is_remove)
	{
		if (ctx->opid)
			gf_filter_pid_remove(ctx->opid);
		ctx->opid = ctx->ipid = NULL;
		return GF_OK;
	}
	if (!gf_filter_pid_check_caps(pid))
		return GF_NOT_SUPPORTED;
	ctx->ipid = pid;
	gf_filter_pid_set_framing_mode(pid, GF_TRUE);
	return GF_OK;
}

static Bool apvdmx_process_event(GF_Filter *filter, const GF_FilterEvent *evt)
{
	GF_APVDmxCtx *ctx = gf_filter_get_udta(filter);
	if (evt->base.type == GF_FEVT_STOP)
		ctx->playing = GF_FALSE;
	if (evt->base.type == GF_FEVT_PLAY)
	{
		ctx->playing = GF_TRUE;
		gf_filter_post_process_task(filter);
	}
	/* the source gives the whole file, once */
	return GF_TRUE;
}

/* The next access unit; 0 at the end, or where the file stops being one */
static u32 apvdmx_unit(const u8 *data, u32 size, u32 at)
{
	u32 len;
	if (size < 8 || at > size - 8)
		return 0;
	len = be32(data + at);
	return len >= 12 && len <= size - at - 4 && be32(data + at + 4) == SIGNATURE ? len : 0;
}

static GF_Err apvdmx_open(GF_Filter *filter, GF_APVDmxCtx *ctx, const u8 *data, u32 size)
{
	oapv_au_info_t info;
	u32 len = apvdmx_unit(data, size, 0), at, count = 0, total = 0;
	int best;
	memset(&info, 0, sizeof(info));
	if (!len || OAPV_FAILED(oapvd_info((void *)(data + 4), (int)len, &info)) || (best = main_frame(&info)) < 0)
		return GF_NON_COMPLIANT_BITSTREAM;
	for (at = 0; (len = apvdmx_unit(data, size, at)); at += len + 4)
	{
		count++;
		total += len;
	}
	if (ctx->fps.num <= 0 || !ctx->fps.den)
	{
		ctx->fps.num = 30;
		ctx->fps.den = 1;
	}
	ctx->opid = gf_filter_pid_new(filter);
	if (!ctx->opid)
		return GF_OUT_OF_MEM;
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_STREAM_TYPE, &PROP_UINT(GF_STREAM_VISUAL));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_CODECID, &PROP_UINT(CODECID_APV));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_WIDTH, &PROP_UINT(info.frm_info[best].w));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_HEIGHT, &PROP_UINT(info.frm_info[best].h));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_FPS, &PROP_FRAC(ctx->fps));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_TIMESCALE, &PROP_UINT(ctx->fps.num));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_NB_FRAMES, &PROP_UINT(count));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_DURATION, &PROP_FRAC64_INT((s64)count * ctx->fps.den, ctx->fps.num));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_BITRATE, &PROP_UINT((u32)((u64)total * 8 * ctx->fps.num / ((u64)count * ctx->fps.den))));
	gf_filter_pid_set_property(ctx->opid, GF_PROP_PID_PLAYBACK_MODE, &PROP_UINT(GF_PLAYBACK_MODE_FASTFORWARD));
	return GF_OK;
}

static GF_Err apvdmx_process(GF_Filter *filter)
{
	GF_APVDmxCtx *ctx = gf_filter_get_udta(filter);
	GF_FilterPacket *pck, *dst;
	const u8 *data;
	u32 size, len;

	pck = gf_filter_pid_get_packet(ctx->ipid);
	if (!pck)
	{
		if (!gf_filter_pid_is_eos(ctx->ipid))
			return GF_OK;
		if (ctx->opid)
			gf_filter_pid_set_eos(ctx->opid);
		return GF_EOS;
	}
	data = gf_filter_pck_get_data(pck, &size);
	if (!data)
	{
		gf_filter_pid_drop_packet(ctx->ipid);
		return GF_IO_ERR;
	}
	if (!ctx->opid)
	{
		GF_Err e = apvdmx_open(filter, ctx, data, size);
		if (e)
		{
			GF_LOG(GF_LOG_ERROR, GF_LOG_CONTAINER, ("[APVDmx] Not a raw APV stream, or a damaged one\n"));
			gf_filter_pid_drop_packet(ctx->ipid);
			gf_filter_setup_failure(filter, e);
			return e;
		}
	}
	if (!ctx->playing)
		return GF_OK;
	/* a unit at a time, as long as the decoder takes them: they are large */
	while (!gf_filter_pid_would_block(ctx->opid))
	{
		len = apvdmx_unit(data, size, ctx->at);
		if (!len)
		{
			if (ctx->at < size)
				GF_LOG(GF_LOG_WARNING, GF_LOG_CONTAINER, ("[APVDmx] Damaged or cut short after %u frames\n", ctx->count));
			gf_filter_pid_drop_packet(ctx->ipid);
			gf_filter_pid_set_eos(ctx->opid);
			return GF_EOS;
		}
		dst = gf_filter_pck_new_ref(ctx->opid, ctx->at, len + 4, pck);
		if (!dst)
			return GF_OUT_OF_MEM;
		gf_filter_pck_set_framing(dst, GF_TRUE, GF_TRUE);
		gf_filter_pck_set_sap(dst, GF_FILTER_SAP_1);
		gf_filter_pck_set_dts(dst, (u64)ctx->count * ctx->fps.den);
		gf_filter_pck_set_cts(dst, (u64)ctx->count * ctx->fps.den);
		gf_filter_pck_set_duration(dst, ctx->fps.den);
		gf_filter_pck_send(dst);
		ctx->count++;
		ctx->at += len + 4;
	}
	return GF_OK;
}

static const char *apvdmx_probe_data(const u8 *data, u32 size, GF_FilterProbeScore *score)
{
	if (size < 16 || be32(data + 4) != SIGNATURE)
		return NULL;
	*score = GF_FPROBE_SUPPORTED;
	return "video/apv";
}

/* No MIME type here: a filter that has some is only given the files that come with
 * one of them, and web servers have none for these. */
static const GF_FilterCapability APVDmxCaps[] = {
	CAP_UINT(GF_CAPS_INPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_FILE),
	CAP_STRING(GF_CAPS_INPUT, GF_PROP_PID_FILE_EXT, "apv"),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_STREAM_TYPE, GF_STREAM_VISUAL),
	CAP_UINT(GF_CAPS_OUTPUT, GF_PROP_PID_CODECID, CODECID_APV),
};

#define OFFS(_n) #_n, offsetof(GF_APVDmxCtx, _n)
static const GF_FilterArgs APVDmxArgs[] = {
	{OFFS(fps), "pictures per second, which a raw stream does not say", GF_PROP_FRACTION, "30/1", NULL, 0},
	{0}};

GF_FilterRegister APVDmxRegister = {
	.name = "apvdmx",
	GF_FS_SET_DESCRIPTION("Raw APV reader")
	GF_FS_SET_HELP("This filter reads raw APV streams (.apv). They do not say their frame rate: 30 pictures per second, unless the option says otherwise.")
	.private_size = sizeof(GF_APVDmxCtx),
	.args = APVDmxArgs,
	SETCAPS(APVDmxCaps),
	.configure_pid = apvdmx_configure_pid,
	.process = apvdmx_process,
	.process_event = apvdmx_process_event,
	.probe_data = apvdmx_probe_data,
};

const GF_FilterRegister *EMSCRIPTEN_KEEPALIVE apvdmx_register(GF_FilterSession *session)
{
	return &APVDmxRegister;
}

#include "filter_register.h"
__attribute__((constructor))
void register_apv(void) {
	gf_filter_auto_register("apvdec", apvdec_register);
	gf_filter_auto_register("apvdmx", apvdmx_register);
}
