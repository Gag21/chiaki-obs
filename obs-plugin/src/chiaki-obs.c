// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

#include <obs-module.h>
#include <util/platform.h>

#include <chiaki/base64.h>
#include <chiaki/common.h>
#include <chiaki/discovery.h>
#include <chiaki/ffmpegdecoder.h>
#include <chiaki/log.h>
#include <chiaki/opusdecoder.h>
#include <chiaki/regist.h>
#include <chiaki/session.h>
#include <chiaki/thread.h>

#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("chiaki-obs", "en-US")

#define S_HOST "host"
#define S_IS_PS5 "is_ps5"
#define S_REGIST_KEY "regist_key"
#define S_MORNING_KEY "morning_key"
#define S_PSN_ACCOUNT_ID "psn_account_id"
#define S_REGIST_PIN "regist_pin"
#define S_RESOLUTION "resolution"
#define S_FPS "fps"
#define S_CODEC "codec"
#define S_BITRATE "bitrate"
#define S_HW_DECODER "hw_decoder"
#define S_CPU_THREADS "cpu_threads"
#define S_WAKE_ON_CONNECT "wake_on_connect"
#define S_AUTO_CONNECT "auto_connect"
#define S_AUTO_RECONNECT "auto_reconnect"
#define S_RECONNECT_DELAY "reconnect_delay_sec"
#define S_LOW_LATENCY_AUDIO "low_latency_audio"
#define S_ENABLE_DUALSENSE "enable_dualsense"
#define S_DISABLE_BITRATE_DOWNGRADE "disable_bitrate_downgrade"
#define S_PACKET_LOSS_MAX_PCT "packet_loss_max_pct"
#define S_DISABLE_RES_DOWNGRADE "disable_res_downgrade"
#define S_DUMP_RAW "dump_raw_bitstream"
#define S_DUMP_RAW_PATH "raw_bitstream_path"

#define CHIAKI_OBS_MAX_BITRATE_KBPS 200000
#define CHIAKI_OBS_MAX_BITRATE_30FPS_KBPS 150000

typedef struct chiaki_obs_source {
	obs_source_t *source;
	ChiakiLog log;

	ChiakiMutex state_mutex;
	ChiakiMutex session_ctrl_mutex;
	ChiakiCond reconnect_cond;
	ChiakiThread reconnect_thread;
	bool reconnect_thread_started;
	bool destroying_source;
	bool worker_starting;
	bool restart_requested;
	bool stop_requested;
	bool session_stopping;
	bool session_cfg_dirty;
	bool wake_on_next_start;
	int in_use_retries_remaining;
	uint64_t restart_due_ns;
	atomic_bool destroying;
	atomic_bool want_connected;
	atomic_bool running;
	atomic_bool connected;
	atomic_int last_quit_reason;
	atomic_ullong last_disconnect_ns;
	atomic_ullong last_rx_ns;

	ChiakiSession session;
	bool session_initialized;
	bool session_stop_callable;

	ChiakiMutex decoder_mutex;
	ChiakiFfmpegDecoder *video_decoder;
	ChiakiCodec active_codec;
	bool waiting_for_idr;
	int idr_skip_count;
	bool hw_transfer_err_logged;
	AVFrame *sw_frame;
	uint8_t param_sets[1024];
	size_t param_sets_size;

	/* 1-frame tick-paced jitter absorber for low-latency audio mode */
	ChiakiMutex pace_mutex;
	AVFrame *pace_ring[4];
	int pace_head;
	int pace_count;
	bool pace_primed;
	bool pace_had_empty;

	ChiakiOpusDecoder opus_decoder;
	bool opus_decoder_initialized;
	uint32_t audio_channels;
	uint32_t audio_rate;

	uint64_t video_start_ns;
	uint64_t last_video_ts_ns;
	atomic_bool reset_audio_clock;
	uint64_t audio_start_ns;
	uint64_t audio_samples_total;

	/* Optional lossless raw Annex-B H.264/HEVC bitstream capture */
	ChiakiMutex dump_mutex;
	FILE *dump_file;
	bool dump_waiting_for_idr;

	/* Cached settings */
	char *host;
	bool is_ps5;
	char *regist_key_str;
	char *morning_key_str;
	char *psn_account_id_str;
	int resolution_preset;
	int fps_preset;
	int codec;
	int bitrate_kbps;
	char *hw_decoder;
	int cpu_threads;
	bool wake_on_connect;
	bool auto_connect;
	bool auto_reconnect;
	int reconnect_delay_sec;
	atomic_bool low_latency_audio;
	bool enable_dualsense;
	bool disable_bitrate_downgrade;
	int packet_loss_max_pct;
	bool disable_res_downgrade;
	bool dump_raw;
	char *dump_raw_path;
} chiaki_obs_source_t;

static void chiaki_obs_log_cb(ChiakiLogLevel level, const char *msg, void *user)
{
	UNUSED_PARAMETER(user);
	int obs_level = LOG_INFO;
	switch (level) {
	case CHIAKI_LOG_ERROR:
		obs_level = LOG_ERROR;
		break;
	case CHIAKI_LOG_WARNING:
		obs_level = LOG_WARNING;
		break;
	case CHIAKI_LOG_INFO:
		obs_level = LOG_INFO;
		break;
	case CHIAKI_LOG_VERBOSE:
	case CHIAKI_LOG_DEBUG:
		obs_level = LOG_DEBUG;
		break;
	}
	blog(obs_level, "[chiaki-obs] %s", msg);
}

static enum video_format av_pix_fmt_to_obs(enum AVPixelFormat pix_fmt)
{
	switch (pix_fmt) {
	case AV_PIX_FMT_YUV420P:
	case AV_PIX_FMT_YUVJ420P:
		return VIDEO_FORMAT_I420;
	case AV_PIX_FMT_NV12:
		return VIDEO_FORMAT_NV12;
	case AV_PIX_FMT_P010LE:
		return VIDEO_FORMAT_P010;
	case AV_PIX_FMT_YUV420P10LE:
		return VIDEO_FORMAT_I010;
	case AV_PIX_FMT_YUV444P:
	case AV_PIX_FMT_YUVJ444P:
		return VIDEO_FORMAT_I444;
	case AV_PIX_FMT_BGRA:
		return VIDEO_FORMAT_BGRA;
	case AV_PIX_FMT_RGBA:
		return VIDEO_FORMAT_RGBA;
	default:
		return VIDEO_FORMAT_NONE;
	}
}

static enum speaker_layout channels_to_obs_speakers(uint32_t channels)
{
	switch (channels) {
	case 1:
		return SPEAKERS_MONO;
	case 2:
		return SPEAKERS_STEREO;
	case 3:
		return SPEAKERS_2POINT1;
	case 4:
		return SPEAKERS_4POINT0;
	case 5:
		return SPEAKERS_4POINT1;
	case 6:
		return SPEAKERS_5POINT1;
	case 8:
		return SPEAKERS_7POINT1;
	default:
		return SPEAKERS_STEREO;
	}
}

static void clear_pace_ring(chiaki_obs_source_t *ctx)
{
	chiaki_mutex_lock(&ctx->pace_mutex);
	while (ctx->pace_count > 0) {
		AVFrame *f = ctx->pace_ring[ctx->pace_head];
		ctx->pace_ring[ctx->pace_head] = NULL;
		ctx->pace_head = (ctx->pace_head + 1) % 4;
		ctx->pace_count--;
		if (f)
			av_frame_free(&f);
	}
	ctx->pace_head = 0;
	ctx->pace_primed = false;
	ctx->pace_had_empty = false;
	chiaki_mutex_unlock(&ctx->pace_mutex);
}

static void output_av_frame_to_obs(chiaki_obs_source_t *ctx, AVFrame *src, double pts_sec,
				   bool use_arrival_ts)
{
	enum video_format obs_fmt = av_pix_fmt_to_obs((enum AVPixelFormat)src->format);
	if (obs_fmt == VIDEO_FORMAT_NONE) {
		blog(LOG_WARNING, "[chiaki-obs] Unsupported AVPixelFormat: %d", src->format);
		return;
	}

	struct obs_source_frame obs_frame;
	memset(&obs_frame, 0, sizeof(obs_frame));
	obs_frame.format = obs_fmt;
	obs_frame.width = (uint32_t)src->width;
	obs_frame.height = (uint32_t)src->height;

	for (int i = 0; i < MAX_AV_PLANES; i++) {
		obs_frame.data[i] = src->data[i];
		obs_frame.linesize[i] = (uint32_t)src->linesize[i];
	}

	uint64_t now_ns = os_gettime_ns();
	uint64_t ts = now_ns;
	if (!use_arrival_ts) {
		if (ctx->video_start_ns == 0)
			ctx->video_start_ns = now_ns;
		uint64_t pts_ns = (pts_sec > 0.0) ? (uint64_t)(pts_sec * 1000000000.0) : 0;
		ts = ctx->video_start_ns + pts_ns;
		if ((now_ns > ts && (now_ns - ts) > 250000000ULL) ||
		    (ts > now_ns && (ts - now_ns) > 250000000ULL)) {
			ctx->video_start_ns = (now_ns >= pts_ns) ? (now_ns - pts_ns) : 0;
			ts = ctx->video_start_ns + pts_ns;
		}
	}
	if (ts <= ctx->last_video_ts_ns)
		ts = ctx->last_video_ts_ns + 1;
	ctx->last_video_ts_ns = ts;
	obs_frame.timestamp = ts;

	enum video_colorspace cs = VIDEO_CS_709;
	enum video_trc trc = VIDEO_TRC_DEFAULT;
	uint16_t max_luminance = 0;
	if (src->colorspace == AVCOL_SPC_BT2020_NCL || src->colorspace == AVCOL_SPC_BT2020_CL ||
	    src->color_trc == AVCOL_TRC_SMPTE2084) {
		cs = VIDEO_CS_2100_PQ;
		trc = VIDEO_TRC_PQ;
		max_luminance = 1000;
	} else if (src->color_trc == AVCOL_TRC_ARIB_STD_B67) {
		cs = VIDEO_CS_2100_HLG;
		trc = VIDEO_TRC_HLG;
		max_luminance = 1000;
	} else if (src->colorspace == AVCOL_SPC_SMPTE170M || src->colorspace == AVCOL_SPC_BT470BG) {
		cs = VIDEO_CS_601;
	}

	enum video_range_type range =
		(src->color_range == AVCOL_RANGE_JPEG) ? VIDEO_RANGE_FULL : VIDEO_RANGE_PARTIAL;
	obs_frame.full_range = (range == VIDEO_RANGE_FULL);
	obs_frame.trc = (uint8_t)trc;
	obs_frame.max_luminance = max_luminance;

	video_format_get_parameters_for_format(
		cs, range, obs_fmt, obs_frame.color_matrix, obs_frame.color_range_min,
		obs_frame.color_range_max);

	obs_source_output_video(ctx->source, &obs_frame);
}

static void on_video_frame_available(ChiakiFfmpegDecoder *decoder, void *user)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)user;
	int32_t frames_lost = 0;
	ChiakiFfmpegFrame cframe = chiaki_ffmpeg_decoder_pull_frame(decoder, &frames_lost);
	if (!cframe.frame)
		return;

	bool low_lat = atomic_load(&ctx->low_latency_audio);
	AVFrame *src = cframe.frame;
	const AVPixFmtDescriptor *desc = av_pix_fmt_desc_get((enum AVPixelFormat)src->format);
	bool is_hw = desc && (desc->flags & AV_PIX_FMT_FLAG_HWACCEL);

	if (low_lat) {
		AVFrame *queued = NULL;
		if (is_hw) {
			queued = av_frame_alloc();
			if (!queued || av_hwframe_transfer_data(queued, src, 0) < 0) {
				if (!ctx->hw_transfer_err_logged) {
					ctx->hw_transfer_err_logged = true;
					blog(LOG_WARNING,
					     "[chiaki-obs] Failed to transfer hardware video frame to system memory.");
				}
				av_frame_free(&queued);
				av_frame_free(&cframe.frame);
				return;
			}
			ctx->hw_transfer_err_logged = false;
			av_frame_copy_props(queued, src);
			av_frame_free(&cframe.frame);
		} else {
			queued = cframe.frame;
			cframe.frame = NULL;
		}

		if (av_pix_fmt_to_obs((enum AVPixelFormat)queued->format) == VIDEO_FORMAT_NONE) {
			blog(LOG_WARNING, "[chiaki-obs] Unsupported AVPixelFormat: %d",
			     queued->format);
			av_frame_free(&queued);
			return;
		}

		AVFrame *dropped = NULL;
		chiaki_mutex_lock(&ctx->pace_mutex);
		if (ctx->pace_count >= 4) {
			dropped = ctx->pace_ring[ctx->pace_head];
			ctx->pace_head = (ctx->pace_head + 1) % 4;
			ctx->pace_count--;
		}
		int slot = (ctx->pace_head + ctx->pace_count) % 4;
		ctx->pace_ring[slot] = queued;
		ctx->pace_count++;
		chiaki_mutex_unlock(&ctx->pace_mutex);
		if (dropped)
			av_frame_free(&dropped);
		return;
	}

	if (is_hw) {
		if (!ctx->sw_frame)
			ctx->sw_frame = av_frame_alloc();
		if (ctx->sw_frame)
			av_frame_unref(ctx->sw_frame);
		if (!ctx->sw_frame || av_hwframe_transfer_data(ctx->sw_frame, src, 0) < 0) {
			if (!ctx->hw_transfer_err_logged) {
				ctx->hw_transfer_err_logged = true;
				blog(LOG_WARNING,
				     "[chiaki-obs] Failed to transfer hardware video frame to system memory.");
			}
			av_frame_free(&cframe.frame);
			return;
		}
		ctx->hw_transfer_err_logged = false;
		av_frame_copy_props(ctx->sw_frame, src);
		src = ctx->sw_frame;
	}

	output_av_frame_to_obs(ctx, src, cframe.pts, false);
	av_frame_free(&cframe.frame);
}

static void chiaki_obs_video_tick(void *data, float seconds)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;
	if (!atomic_load(&ctx->low_latency_audio)) {
		if (ctx->pace_count > 0)
			clear_pace_ring(ctx);
		return;
	}

	double obs_tick_ms = (double)seconds * 1000.0;
	double src_frame_ms = (ctx->fps_preset == CHIAKI_VIDEO_FPS_PRESET_30) ? 33.3667 : 16.6833;
	int prime_target = (obs_tick_ms >= src_frame_ms * 0.85) ? 2 : 1;

	AVFrame *out = NULL;
	AVFrame *drop1 = NULL;
	AVFrame *drop2 = NULL;

	chiaki_mutex_lock(&ctx->pace_mutex);
	if (!ctx->pace_primed) {
		if (ctx->pace_count >= prime_target) {
			ctx->pace_primed = true;
			ctx->pace_had_empty = false;
		} else {
			chiaki_mutex_unlock(&ctx->pace_mutex);
			return;
		}
	}

	if (ctx->pace_count == 0) {
		/* Re-prime after two consecutive empty ticks (handles 30->60 cleanly) */
		if (ctx->pace_had_empty || prime_target == 2)
			ctx->pace_primed = false;
		ctx->pace_had_empty = true;
		chiaki_mutex_unlock(&ctx->pace_mutex);
		return;
	}
	ctx->pace_had_empty = false;

	/* Keep latency bounded if producer outpaces OBS tick */
	if (ctx->pace_count >= 4) {
		drop1 = ctx->pace_ring[ctx->pace_head];
		ctx->pace_ring[ctx->pace_head] = NULL;
		ctx->pace_head = (ctx->pace_head + 1) % 4;
		ctx->pace_count--;
	}
	if (obs_tick_ms > src_frame_ms * 1.25 && ctx->pace_count >= 2) {
		drop2 = ctx->pace_ring[ctx->pace_head];
		ctx->pace_ring[ctx->pace_head] = NULL;
		ctx->pace_head = (ctx->pace_head + 1) % 4;
		ctx->pace_count--;
	}

	out = ctx->pace_ring[ctx->pace_head];
	ctx->pace_ring[ctx->pace_head] = NULL;
	ctx->pace_head = (ctx->pace_head + 1) % 4;
	ctx->pace_count--;
	chiaki_mutex_unlock(&ctx->pace_mutex);

	if (drop1)
		av_frame_free(&drop1);
	if (drop2)
		av_frame_free(&drop2);
	if (out) {
		output_av_frame_to_obs(ctx, out, 0.0, true);
		av_frame_free(&out);
	}
}

static bool is_param_nalu(uint8_t header_byte, ChiakiCodec codec)
{
	if (codec == CHIAKI_CODEC_H264) {
		uint8_t nt = header_byte & 0x1F;
		return nt == 7 || nt == 8;
	}
	uint8_t nt = (header_byte >> 1) & 0x3F;
	return nt == 32 || nt == 33 || nt == 34;
}

static bool is_idr_nalu(uint8_t header_byte, ChiakiCodec codec)
{
	if (codec == CHIAKI_CODEC_H264)
		return (header_byte & 0x1F) == 5;
	uint8_t nt = (header_byte >> 1) & 0x3F;
	return nt == 19 || nt == 20;
}

static size_t find_annexb_start_code(const uint8_t *buf, size_t len, size_t pos, size_t *sc_len)
{
	for (size_t i = pos; i + 3 < len; i++) {
		if (buf[i] == 0 && buf[i + 1] == 0) {
			if (buf[i + 2] == 1) {
				*sc_len = 3;
				return i;
			}
			if (buf[i + 2] == 0 && i + 4 < len && buf[i + 3] == 1) {
				*sc_len = 4;
				return i;
			}
		}
	}
	return len;
}

static void inspect_and_cache_annexb(chiaki_obs_source_t *ctx, const uint8_t *buf, size_t len,
				     ChiakiCodec codec, bool *out_has_params, bool *out_has_idr)
{
	bool has_params = false;
	bool has_idr = false;
	if (!buf || len < 5) {
		*out_has_params = false;
		*out_has_idr = false;
		return;
	}

	uint8_t new_params[1024];
	size_t new_params_sz = 0;

	size_t sc_len = 0;
	size_t pos = find_annexb_start_code(buf, len, 0, &sc_len);
	while (pos < len) {
		size_t nal_hdr = pos + sc_len;
		size_t next_sc_len = 0;
		size_t next_pos = find_annexb_start_code(buf, len, nal_hdr + 1, &next_sc_len);
		if (nal_hdr < len) {
			uint8_t hdr = buf[nal_hdr];
			if (is_param_nalu(hdr, codec)) {
				has_params = true;
				size_t nal_len = next_pos - pos;
				if (new_params_sz + nal_len <= sizeof(new_params)) {
					memcpy(new_params + new_params_sz, buf + pos, nal_len);
					new_params_sz += nal_len;
				}
			} else if (is_idr_nalu(hdr, codec)) {
				has_idr = true;
			}
		}
		pos = next_pos;
		sc_len = next_sc_len;
	}

	if (has_params && new_params_sz > 0) {
		memcpy(ctx->param_sets, new_params, new_params_sz);
		ctx->param_sets_size = new_params_sz;
	}

	*out_has_params = has_params;
	*out_has_idr = has_idr;
}

static bool on_video_sample(uint8_t *buf, size_t buf_size, int32_t frames_lost,
			    bool frame_recovered, void *user)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)user;
	atomic_store(&ctx->last_rx_ns, (unsigned long long)os_gettime_ns());

	bool has_params = false;
	bool has_idr = false;
	bool ret = true;

	chiaki_mutex_lock(&ctx->decoder_mutex);
	inspect_and_cache_annexb(ctx, buf, buf_size, ctx->active_codec, &has_params, &has_idr);

	chiaki_mutex_lock(&ctx->dump_mutex);
	if (ctx->dump_file && buf && buf_size > 0) {
		if (!ctx->dump_waiting_for_idr || has_idr) {
			if (ctx->dump_waiting_for_idr && !has_params && ctx->param_sets_size > 0)
				fwrite(ctx->param_sets, 1, ctx->param_sets_size, ctx->dump_file);
			fwrite(buf, 1, buf_size, ctx->dump_file);
			ctx->dump_waiting_for_idr = false;
		}
	}
	chiaki_mutex_unlock(&ctx->dump_mutex);

	if (ctx->video_decoder) {
		bool prepend_params = false;
		if (ctx->waiting_for_idr) {
			if (has_idr || ++ctx->idr_skip_count >= 120) {
				ctx->waiting_for_idr = false;
				ctx->idr_skip_count = 0;
				prepend_params = has_idr && !has_params && ctx->param_sets_size > 0;
			} else {
				chiaki_mutex_unlock(&ctx->decoder_mutex);
				return true;
			}
		}

		if (prepend_params) {
			size_t total_sz = ctx->param_sets_size + buf_size;
			uint8_t *combined = bmalloc(total_sz);
			if (combined) {
				memcpy(combined, ctx->param_sets, ctx->param_sets_size);
				memcpy(combined + ctx->param_sets_size, buf, buf_size);
				ret = chiaki_ffmpeg_decoder_video_sample_cb(
					combined, total_sz, frames_lost, frame_recovered,
					ctx->video_decoder);
				bfree(combined);
			} else {
				ret = chiaki_ffmpeg_decoder_video_sample_cb(
					buf, buf_size, frames_lost, frame_recovered,
					ctx->video_decoder);
			}
		} else {
			ret = chiaki_ffmpeg_decoder_video_sample_cb(
				buf, buf_size, frames_lost, frame_recovered, ctx->video_decoder);
		}
	}
	chiaki_mutex_unlock(&ctx->decoder_mutex);
	return ret;
}

static void on_audio_settings(uint32_t channels, uint32_t rate, void *user)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)user;
	ctx->audio_channels = channels;
	ctx->audio_rate = rate;
	blog(LOG_INFO, "[chiaki-obs] Audio stream: %u Hz, %u channels", rate, channels);
}

static void on_audio_frame(int16_t *buf, size_t samples_count, void *user)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)user;
	if (!buf || samples_count == 0 || ctx->audio_rate == 0)
		return;

	uint64_t now_ns = os_gettime_ns();
	atomic_store(&ctx->last_rx_ns, (unsigned long long)now_ns);

	struct obs_source_audio audio;
	memset(&audio, 0, sizeof(audio));
	audio.data[0] = (const uint8_t *)buf;
	audio.frames = (uint32_t)samples_count;
	audio.speakers = channels_to_obs_speakers(ctx->audio_channels);
	audio.format = AUDIO_FORMAT_16BIT;
	audio.samples_per_sec = ctx->audio_rate;

	if (atomic_load(&ctx->low_latency_audio)) {
		audio.timestamp = now_ns;
	} else {
		uint64_t expected_ts =
			ctx->audio_start_ns +
			(ctx->audio_samples_total * 1000000000ULL) / ctx->audio_rate;
		if (atomic_exchange(&ctx->reset_audio_clock, false) || ctx->audio_start_ns == 0 ||
		    (now_ns > expected_ts && (now_ns - expected_ts) > 250000000ULL) ||
		    (expected_ts > now_ns && (expected_ts - now_ns) > 250000000ULL)) {
			ctx->audio_start_ns = now_ns;
			ctx->audio_samples_total = 0;
			expected_ts = now_ns;
		}
		audio.timestamp = expected_ts;
		ctx->audio_samples_total += samples_count;
	}

	obs_source_output_audio(ctx->source, &audio);
}

static void on_session_event(ChiakiEvent *event, void *user)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)user;
	switch (event->type) {
	case CHIAKI_EVENT_CONNECTED:
		blog(LOG_INFO, "[chiaki-obs] Connected to console!");
		atomic_store(&ctx->last_rx_ns, (unsigned long long)os_gettime_ns());
		atomic_store(&ctx->connected, true);
		chiaki_mutex_lock(&ctx->state_mutex);
		ctx->in_use_retries_remaining = 0;
		ctx->session_cfg_dirty = false;
		ctx->session_stopping = false;
		chiaki_mutex_unlock(&ctx->state_mutex);
		atomic_store(&ctx->last_quit_reason, CHIAKI_QUIT_REASON_NONE);
		break;
	case CHIAKI_EVENT_QUIT:
		blog(LOG_INFO, "[chiaki-obs] Session quit: %s (%s)",
		     chiaki_quit_reason_string(event->quit.reason),
		     event->quit.reason_str ? event->quit.reason_str : "");
		atomic_store(&ctx->last_quit_reason, (int)event->quit.reason);
		atomic_store(&ctx->last_disconnect_ns, (unsigned long long)os_gettime_ns());
		atomic_store(&ctx->connected, false);
		atomic_store(&ctx->running, false);
		if (!atomic_load(&ctx->destroying))
			obs_source_output_video(ctx->source, NULL);
		chiaki_cond_signal(&ctx->reconnect_cond);
		break;
	case CHIAKI_EVENT_LOGIN_PIN_REQUEST:
		blog(LOG_WARNING, "[chiaki-obs] Console requested login PIN");
		break;
	default:
		break;
	}
}

static bool decode_key_field(const char *str, uint8_t *out, size_t out_len)
{
	if (!str || !str[0])
		return false;
	size_t len = strlen(str);
	size_t decoded_sz = out_len;
	if (chiaki_base64_decode(str, len, out, &decoded_sz) == CHIAKI_ERR_SUCCESS &&
	    decoded_sz == out_len) {
		return true;
	}
	if (len <= out_len) {
		memset(out, 0, out_len);
		memcpy(out, str, len);
		return true;
	}
	return false;
}

typedef struct chiaki_connect_cfg {
	char *host;
	bool is_ps5;
	char *regist_key_str;
	char *morning_key_str;
	char *psn_account_id_str;
	int resolution_preset;
	int fps_preset;
	int codec;
	int bitrate_kbps;
	char *hw_decoder;
	int cpu_threads;
	bool wake_on_connect;
	bool enable_dualsense;
	bool disable_bitrate_downgrade;
	int packet_loss_max_pct;
	bool disable_res_downgrade;
	bool dump_raw;
	char *dump_raw_path;
	bool low_latency_audio;
} chiaki_connect_cfg_t;

static void free_connect_cfg(chiaki_connect_cfg_t *cfg)
{
	bfree(cfg->host);
	bfree(cfg->regist_key_str);
	bfree(cfg->morning_key_str);
	bfree(cfg->psn_account_id_str);
	bfree(cfg->hw_decoder);
	bfree(cfg->dump_raw_path);
	memset(cfg, 0, sizeof(*cfg));
}

static chiaki_connect_cfg_t snapshot_cfg_locked(const chiaki_obs_source_t *ctx)
{
	chiaki_connect_cfg_t cfg;
	memset(&cfg, 0, sizeof(cfg));
	cfg.host = bstrdup(ctx->host ? ctx->host : "");
	cfg.is_ps5 = ctx->is_ps5;
	cfg.regist_key_str = bstrdup(ctx->regist_key_str ? ctx->regist_key_str : "");
	cfg.morning_key_str = bstrdup(ctx->morning_key_str ? ctx->morning_key_str : "");
	cfg.psn_account_id_str = bstrdup(ctx->psn_account_id_str ? ctx->psn_account_id_str : "");
	cfg.resolution_preset = ctx->resolution_preset;
	cfg.fps_preset = ctx->fps_preset;
	cfg.codec = ctx->codec;
	cfg.bitrate_kbps = ctx->bitrate_kbps;
	cfg.hw_decoder = bstrdup(ctx->hw_decoder ? ctx->hw_decoder : "none");
	cfg.cpu_threads = ctx->cpu_threads;
	cfg.wake_on_connect = ctx->wake_on_connect;
	cfg.enable_dualsense = ctx->enable_dualsense;
	cfg.disable_bitrate_downgrade = ctx->disable_bitrate_downgrade;
	cfg.packet_loss_max_pct = ctx->packet_loss_max_pct;
	cfg.disable_res_downgrade = ctx->disable_res_downgrade;
	cfg.dump_raw = ctx->dump_raw;
	cfg.dump_raw_path = bstrdup(ctx->dump_raw_path ? ctx->dump_raw_path : "");
	cfg.low_latency_audio = atomic_load(&ctx->low_latency_audio);
	return cfg;
}

static bool is_cfg_connectable_locked(const chiaki_obs_source_t *ctx)
{
	uint8_t dummy[CHIAKI_SESSION_AUTH_SIZE];
	return ctx->host && ctx->host[0] &&
	       decode_key_field(ctx->regist_key_str, dummy, sizeof(dummy));
}

/* Signal an in-flight session to stop without blocking on chiaki_session_join(). */
static void request_active_session_stop(chiaki_obs_source_t *ctx)
{
	chiaki_mutex_lock(&ctx->session_ctrl_mutex);
	if (ctx->session_stop_callable) {
		ctx->session_stop_callable = false;
		chiaki_session_stop(&ctx->session);
	}
	chiaki_mutex_unlock(&ctx->session_ctrl_mutex);
}

static void stop_stream_worker(chiaki_obs_source_t *ctx)
{
	request_active_session_stop(ctx);

	if (ctx->session_initialized) {
		chiaki_session_join(&ctx->session);
		chiaki_session_fini(&ctx->session);
		ctx->session_initialized = false;
	}

	chiaki_mutex_lock(&ctx->decoder_mutex);
	ChiakiFfmpegDecoder *old_dec = ctx->video_decoder;
	AVFrame *old_sw = ctx->sw_frame;
	ctx->video_decoder = NULL;
	ctx->sw_frame = NULL;
	ctx->waiting_for_idr = false;
	ctx->idr_skip_count = 0;
	ctx->hw_transfer_err_logged = false;
	ctx->param_sets_size = 0;
	chiaki_mutex_unlock(&ctx->decoder_mutex);

	if (old_dec) {
		chiaki_ffmpeg_decoder_fini(old_dec);
		bfree(old_dec);
	}
	if (old_sw)
		av_frame_free(&old_sw);
	clear_pace_ring(ctx);

	if (ctx->opus_decoder_initialized) {
		chiaki_opus_decoder_fini(&ctx->opus_decoder);
		ctx->opus_decoder_initialized = false;
	}

	chiaki_mutex_lock(&ctx->dump_mutex);
	if (ctx->dump_file) {
		fclose(ctx->dump_file);
		ctx->dump_file = NULL;
	}
	ctx->dump_waiting_for_idr = false;
	chiaki_mutex_unlock(&ctx->dump_mutex);

	atomic_store(&ctx->running, false);
	atomic_store(&ctx->connected, false);
	atomic_store(&ctx->last_rx_ns, 0);
	ctx->video_start_ns = 0;
	ctx->last_video_ts_ns = 0;
	atomic_store(&ctx->reset_audio_clock, true);
	ctx->audio_start_ns = 0;
	ctx->audio_samples_total = 0;
	if (!atomic_load(&ctx->destroying))
		obs_source_output_video(ctx->source, NULL);
}

static bool str_eq(const char *a, const char *b)
{
	return strcmp(a ? a : "", b ? b : "") == 0;
}

static double compute_packet_loss_max_vals(bool disable_downgrade, int pct)
{
	if (disable_downgrade)
		return 0.0;
	if (pct < 0)
		pct = 0;
	if (pct > 100)
		pct = 100;
	return (double)pct / 100.0;
}

static void apply_low_latency_audio(chiaki_obs_source_t *ctx, bool enabled)
{
	obs_source_set_async_unbuffered(ctx->source, enabled);
	obs_source_set_async_decoupled(ctx->source, enabled);
	atomic_store(&ctx->low_latency_audio, enabled);
	atomic_store(&ctx->reset_audio_clock, true);
	chiaki_mutex_lock(&ctx->session_ctrl_mutex);
	if (ctx->session_stop_callable)
		chiaki_session_set_low_latency_audio(&ctx->session, enabled);
	chiaki_mutex_unlock(&ctx->session_ctrl_mutex);
}

static bool open_dump_file_cfg(chiaki_obs_source_t *ctx, bool mid_stream, bool dump_raw,
			       const char *dump_raw_path)
{
	bool opened = false;
	chiaki_mutex_lock(&ctx->dump_mutex);
	if (ctx->dump_file) {
		fclose(ctx->dump_file);
		ctx->dump_file = NULL;
	}
	ctx->dump_waiting_for_idr = false;
	if (dump_raw && dump_raw_path && dump_raw_path[0]) {
		ctx->dump_file = os_fopen(dump_raw_path, "wb");
		if (!ctx->dump_file) {
			blog(LOG_WARNING, "[chiaki-obs] Failed to open raw bitstream path: %s",
			     dump_raw_path);
		} else {
			ctx->dump_waiting_for_idr = mid_stream;
			blog(LOG_INFO, "[chiaki-obs] Recording raw bitstream to: %s",
			     dump_raw_path);
			opened = true;
		}
	}
	chiaki_mutex_unlock(&ctx->dump_mutex);
	return opened;
}

static const char *normalize_hw_decoder(const char *val)
{
	if (!val || !val[0] || strcmp(val, "none") == 0 ||
	    strcmp(val, "Software (CPU YUV)") == 0 ||
	    strcmp(val, "Software (Lossless CPU YUV)") == 0)
		return NULL;
	if (strcmp(val, "D3D11VA (Windows)") == 0)
		return "d3d11va";
	if (strcmp(val, "DXVA2 (Windows)") == 0)
		return "dxva2";
	if (strcmp(val, "CUDA / NVDEC") == 0)
		return "cuda";
	if (strcmp(val, "VA-API (Linux)") == 0)
		return "vaapi";
	if (strcmp(val, "VideoToolbox (macOS)") == 0)
		return "videotoolbox";
	return val;
}

static ChiakiFfmpegDecoder *create_video_decoder_cfg(chiaki_obs_source_t *ctx, ChiakiCodec codec,
						     int fps_preset, const char *hw_decoder_str,
						     int cpu_threads)
{
	const char *hw_name = normalize_hw_decoder(hw_decoder_str);
	int fps = (fps_preset == CHIAKI_VIDEO_FPS_PRESET_30) ? 30 : 60;

	ChiakiFfmpegDecoder *dec = bzalloc(sizeof(ChiakiFfmpegDecoder));
	ChiakiErrorCode err = chiaki_ffmpeg_decoder_init_threads(
		dec, &ctx->log, codec, fps, hw_name, NULL,
		hw_name ? 1 : cpu_threads, on_video_frame_available, ctx);
	if (err != CHIAKI_ERR_SUCCESS && hw_name != NULL) {
		blog(LOG_WARNING,
		     "[chiaki-obs] Hardware decoder '%s' unavailable, falling back to software decoder.",
		     hw_name);
		err = chiaki_ffmpeg_decoder_init_threads(
			dec, &ctx->log, codec, fps, NULL, NULL,
			cpu_threads, on_video_frame_available, ctx);
	}
	if (err != CHIAKI_ERR_SUCCESS) {
		blog(LOG_ERROR, "[chiaki-obs] Failed to init FFmpeg decoder: %s",
		     chiaki_error_string(err));
		bfree(dec);
		return NULL;
	}
	return dec;
}

static bool init_video_decoder_cfg(chiaki_obs_source_t *ctx, const chiaki_connect_cfg_t *cfg)
{
	ChiakiFfmpegDecoder *new_dec = create_video_decoder_cfg(
		ctx, (ChiakiCodec)cfg->codec, cfg->fps_preset, cfg->hw_decoder, cfg->cpu_threads);
	if (!new_dec)
		return false;

	chiaki_mutex_lock(&ctx->decoder_mutex);
	ChiakiFfmpegDecoder *old_dec = ctx->video_decoder;
	AVFrame *old_sw = ctx->sw_frame;
	ctx->video_decoder = new_dec;
	ctx->active_codec = (ChiakiCodec)cfg->codec;
	ctx->hw_transfer_err_logged = false;
	ctx->sw_frame = NULL;
	chiaki_mutex_unlock(&ctx->decoder_mutex);

	if (old_dec) {
		chiaki_ffmpeg_decoder_fini(old_dec);
		bfree(old_dec);
	}
	if (old_sw)
		av_frame_free(&old_sw);
	clear_pace_ring(ctx);
	return true;
}

static bool swap_video_decoder_live(chiaki_obs_source_t *ctx, int codec, int fps_preset,
				    const char *hw_decoder_str, int cpu_threads)
{
	ChiakiFfmpegDecoder *new_dec = create_video_decoder_cfg(
		ctx, (ChiakiCodec)codec, fps_preset, hw_decoder_str, cpu_threads);
	if (!new_dec)
		return false;

	chiaki_mutex_lock(&ctx->decoder_mutex);
	ChiakiFfmpegDecoder *old_dec = ctx->video_decoder;
	AVFrame *old_sw = ctx->sw_frame;
	ctx->video_decoder = new_dec;
	ctx->active_codec = (ChiakiCodec)codec;
	ctx->sw_frame = NULL;
	ctx->waiting_for_idr = true;
	ctx->idr_skip_count = 0;
	ctx->hw_transfer_err_logged = false;
	chiaki_mutex_unlock(&ctx->decoder_mutex);

	if (old_dec) {
		chiaki_ffmpeg_decoder_fini(old_dec);
		bfree(old_dec);
	}
	if (old_sw)
		av_frame_free(&old_sw);
	clear_pace_ring(ctx);

	chiaki_mutex_lock(&ctx->session_ctrl_mutex);
	if (ctx->session_stop_callable) {
		chiaki_session_request_idr(&ctx->session);
		blog(LOG_INFO, "[chiaki-obs] Switched video decoder live without disconnecting.");
	}
	chiaki_mutex_unlock(&ctx->session_ctrl_mutex);
	return true;
}

typedef struct chiaki_live_diff {
	bool apply_low_latency;
	bool new_low_latency;
	bool apply_decoder;
	int dec_codec;
	int dec_fps;
	char *dec_hw_copy;
	int dec_threads;
	bool apply_loss;
	double new_loss_max;
	bool apply_dump;
	bool dump_raw;
	char *dump_path_copy;
} chiaki_live_diff_t;

static void free_live_diff(chiaki_live_diff_t *diff)
{
	bfree(diff->dec_hw_copy);
	bfree(diff->dump_path_copy);
	memset(diff, 0, sizeof(*diff));
}

static bool settings_need_session_restart_locked(const chiaki_obs_source_t *ctx,
						 obs_data_t *settings)
{
	const char *new_host = obs_data_get_string(settings, S_HOST);
	bool new_is_ps5 = obs_data_get_bool(settings, S_IS_PS5);
	const char *new_regist_key = obs_data_get_string(settings, S_REGIST_KEY);
	const char *new_morning_key = obs_data_get_string(settings, S_MORNING_KEY);
	const char *new_psn_id = obs_data_get_string(settings, S_PSN_ACCOUNT_ID);
	int new_res = (int)obs_data_get_int(settings, S_RESOLUTION);
	int new_fps = (int)obs_data_get_int(settings, S_FPS);
	int new_codec = (int)obs_data_get_int(settings, S_CODEC);
	int new_bitrate = (int)obs_data_get_int(settings, S_BITRATE);
	bool new_enable_dualsense = obs_data_get_bool(settings, S_ENABLE_DUALSENSE);
	bool new_disable_res = obs_data_get_bool(settings, S_DISABLE_RES_DOWNGRADE);

	return !str_eq(ctx->host, new_host) || ctx->is_ps5 != new_is_ps5 ||
	       !str_eq(ctx->regist_key_str, new_regist_key) ||
	       !str_eq(ctx->morning_key_str, new_morning_key) ||
	       !str_eq(ctx->psn_account_id_str, new_psn_id) ||
	       ctx->resolution_preset != new_res || ctx->fps_preset != new_fps ||
	       ctx->codec != new_codec || ctx->bitrate_kbps != new_bitrate ||
	       ctx->enable_dualsense != new_enable_dualsense ||
	       ctx->disable_res_downgrade != new_disable_res;
}

static chiaki_live_diff_t build_live_diff_from_settings_locked(const chiaki_obs_source_t *ctx,
								obs_data_t *settings,
								bool include_session_live)
{
	chiaki_live_diff_t diff;
	memset(&diff, 0, sizeof(diff));

	bool new_low_lat = obs_data_get_bool(settings, S_LOW_LATENCY_AUDIO);
	if (atomic_load(&ctx->low_latency_audio) != new_low_lat) {
		diff.apply_low_latency = true;
		diff.new_low_latency = new_low_lat;
	}
	if (!include_session_live)
		return diff;

	const char *new_hw = obs_data_get_string(settings, S_HW_DECODER);
	int new_cpu_threads = (int)obs_data_get_int(settings, S_CPU_THREADS);
	const char *old_hw_norm = normalize_hw_decoder(ctx->hw_decoder);
	const char *new_hw_norm = normalize_hw_decoder(new_hw);
	if (!str_eq(old_hw_norm, new_hw_norm) ||
	    (new_hw_norm == NULL && ctx->cpu_threads != new_cpu_threads)) {
		diff.apply_decoder = true;
		diff.dec_codec = (int)obs_data_get_int(settings, S_CODEC);
		diff.dec_fps = (int)obs_data_get_int(settings, S_FPS);
		diff.dec_hw_copy = bstrdup(new_hw && new_hw[0] ? new_hw : "none");
		diff.dec_threads = new_cpu_threads;
	}

	bool new_disable_bitrate = obs_data_get_bool(settings, S_DISABLE_BITRATE_DOWNGRADE);
	int new_loss_pct = (int)obs_data_get_int(settings, S_PACKET_LOSS_MAX_PCT);
	if (ctx->disable_bitrate_downgrade != new_disable_bitrate ||
	    (!new_disable_bitrate && ctx->packet_loss_max_pct != new_loss_pct)) {
		diff.apply_loss = true;
		diff.new_loss_max = compute_packet_loss_max_vals(new_disable_bitrate, new_loss_pct);
	}

	bool new_dump_raw = obs_data_get_bool(settings, S_DUMP_RAW);
	const char *new_dump_path = obs_data_get_string(settings, S_DUMP_RAW_PATH);
	if (ctx->dump_raw != new_dump_raw ||
	    (new_dump_raw && !str_eq(ctx->dump_raw_path, new_dump_path))) {
		diff.apply_dump = true;
		diff.dump_raw = new_dump_raw;
		diff.dump_path_copy = bstrdup(new_dump_path ? new_dump_path : "");
	}

	return diff;
}

static void apply_live_diff(chiaki_obs_source_t *ctx, chiaki_live_diff_t *diff)
{
	if (diff->apply_low_latency)
		apply_low_latency_audio(ctx, diff->new_low_latency);

	if (diff->apply_decoder && diff->dec_hw_copy) {
		swap_video_decoder_live(ctx, diff->dec_codec, diff->dec_fps, diff->dec_hw_copy,
					diff->dec_threads);
	}

	if (diff->apply_loss) {
		chiaki_mutex_lock(&ctx->session_ctrl_mutex);
		if (ctx->session_stop_callable) {
			chiaki_session_set_packet_loss_max(&ctx->session, diff->new_loss_max);
			blog(LOG_INFO,
			     "[chiaki-obs] Updated quality-lock packet loss max to %.0f%% live without disconnecting.",
			     diff->new_loss_max * 100.0);
		}
		chiaki_mutex_unlock(&ctx->session_ctrl_mutex);
	}

	if (diff->apply_dump) {
		bool opened = open_dump_file_cfg(ctx, true, diff->dump_raw, diff->dump_path_copy);
		chiaki_mutex_lock(&ctx->session_ctrl_mutex);
		if (ctx->session_stop_callable) {
			if (opened)
				chiaki_session_request_idr(&ctx->session);
			blog(LOG_INFO,
			     "[chiaki-obs] Updated raw bitstream dump live without disconnecting.");
		}
		chiaki_mutex_unlock(&ctx->session_ctrl_mutex);
	}

	free_live_diff(diff);
}

static bool worker_should_abort(chiaki_obs_source_t *ctx)
{
	chiaki_mutex_lock(&ctx->state_mutex);
	bool abort = ctx->destroying_source || ctx->stop_requested || ctx->restart_requested ||
		     !atomic_load(&ctx->want_connected);
	chiaki_mutex_unlock(&ctx->state_mutex);
	return abort;
}

static bool start_stream_cfg(chiaki_obs_source_t *ctx, const chiaki_connect_cfg_t *cfg,
			     bool allow_wake)
{
	stop_stream_worker(ctx);

	atomic_store(&ctx->last_quit_reason, CHIAKI_QUIT_REASON_NONE);

	if (!cfg->host || !cfg->host[0]) {
		blog(LOG_WARNING, "[chiaki-obs] Host IP is empty, cannot connect.");
		return false;
	}

	ChiakiConnectInfo info;
	memset(&info, 0, sizeof(info));
	info.ps5 = cfg->is_ps5;
	info.host = cfg->host;
	info.enable_dualsense = cfg->enable_dualsense;
	info.enable_idr_on_fec_failure = true;
	info.video_profile_auto_downgrade = !cfg->disable_res_downgrade;
	info.packet_loss_max =
		compute_packet_loss_max_vals(cfg->disable_bitrate_downgrade,
					     cfg->packet_loss_max_pct);
	info.low_latency_audio = cfg->low_latency_audio;

	if (!decode_key_field(cfg->regist_key_str, (uint8_t *)info.regist_key,
			      sizeof(info.regist_key))) {
		blog(LOG_WARNING,
		     "[chiaki-obs] Registration key missing or invalid (expected 16-byte ASCII or Base64).");
		return false;
	}

	if (cfg->morning_key_str && cfg->morning_key_str[0]) {
		decode_key_field(cfg->morning_key_str, info.morning, sizeof(info.morning));
	}

	if (cfg->psn_account_id_str && cfg->psn_account_id_str[0]) {
		size_t sz = sizeof(info.psn_account_id);
		chiaki_base64_decode(cfg->psn_account_id_str, strlen(cfg->psn_account_id_str),
				     info.psn_account_id, &sz);
	}

	chiaki_connect_video_profile_preset(
		&info.video_profile, (ChiakiVideoResolutionPreset)cfg->resolution_preset,
		(ChiakiVideoFPSPreset)cfg->fps_preset);
	info.video_profile.codec = (ChiakiCodec)cfg->codec;
	if (cfg->bitrate_kbps > 0) {
		unsigned int req_bitrate = (unsigned int)cfg->bitrate_kbps;
		if (req_bitrate > CHIAKI_OBS_MAX_BITRATE_KBPS)
			req_bitrate = CHIAKI_OBS_MAX_BITRATE_KBPS;
		if (cfg->fps_preset == CHIAKI_VIDEO_FPS_PRESET_30 &&
		    req_bitrate > CHIAKI_OBS_MAX_BITRATE_30FPS_KBPS) {
			blog(LOG_INFO,
			     "[chiaki-obs] Clamping 30 fps bitrate request from %u to %u kbps for PS5 stability.",
			     req_bitrate, CHIAKI_OBS_MAX_BITRATE_30FPS_KBPS);
			req_bitrate = CHIAKI_OBS_MAX_BITRATE_30FPS_KBPS;
		}
		info.video_profile.bitrate = req_bitrate;
	}

	if (cfg->wake_on_connect && allow_wake) {
		char wake_key[sizeof(info.regist_key) + 1];
		memcpy(wake_key, info.regist_key, sizeof(info.regist_key));
		wake_key[sizeof(info.regist_key)] = '\0';
		uint64_t cred = (uint64_t)strtoull(wake_key, NULL, 16);
		chiaki_discovery_wakeup(&ctx->log, NULL, cfg->host, cred, cfg->is_ps5);
	}

	if (worker_should_abort(ctx))
		return false;

	if (!init_video_decoder_cfg(ctx, cfg))
		return false;

	if (worker_should_abort(ctx)) {
		stop_stream_worker(ctx);
		return false;
	}

	chiaki_opus_decoder_init(&ctx->opus_decoder, &ctx->log);
	chiaki_opus_decoder_set_cb(&ctx->opus_decoder, on_audio_settings, on_audio_frame, ctx);
	ctx->opus_decoder_initialized = true;

	open_dump_file_cfg(ctx, false, cfg->dump_raw, cfg->dump_raw_path);

	chiaki_mutex_lock(&ctx->session_ctrl_mutex);
	ChiakiErrorCode err = chiaki_session_init(&ctx->session, &info, &ctx->log);
	if (err != CHIAKI_ERR_SUCCESS) {
		chiaki_mutex_unlock(&ctx->session_ctrl_mutex);
		blog(LOG_ERROR, "[chiaki-obs] Failed to init Chiaki session: %s",
		     chiaki_error_string(err));
		stop_stream_worker(ctx);
		return false;
	}
	ctx->session_initialized = true;

	chiaki_session_set_event_cb(&ctx->session, on_session_event, ctx);
	chiaki_session_set_video_sample_cb(&ctx->session, on_video_sample, ctx);

	ChiakiAudioSink audio_sink;
	chiaki_opus_decoder_get_sink(&ctx->opus_decoder, &audio_sink);
	chiaki_session_set_audio_sink(&ctx->session, &audio_sink);

	err = chiaki_session_start(&ctx->session);
	if (err != CHIAKI_ERR_SUCCESS) {
		chiaki_mutex_unlock(&ctx->session_ctrl_mutex);
		blog(LOG_ERROR, "[chiaki-obs] Failed to start Chiaki session: %s",
		     chiaki_error_string(err));
		stop_stream_worker(ctx);
		return false;
	}

	ctx->session_stop_callable = true;
	atomic_store(&ctx->last_rx_ns, (unsigned long long)os_gettime_ns());
	atomic_store(&ctx->running, true);
	chiaki_mutex_unlock(&ctx->session_ctrl_mutex);

	if (worker_should_abort(ctx)) {
		request_active_session_stop(ctx);
		return true;
	}

	/* Reconcile any live-only settings edited while worker_starting was in flight */
	chiaki_live_diff_t startup_diff;
	memset(&startup_diff, 0, sizeof(startup_diff));
	chiaki_mutex_lock(&ctx->state_mutex);
	bool cur_low_lat = atomic_load(&ctx->low_latency_audio);
	if (cur_low_lat != cfg->low_latency_audio) {
		startup_diff.apply_low_latency = true;
		startup_diff.new_low_latency = cur_low_lat;
	}
	const char *cfg_hw_norm = normalize_hw_decoder(cfg->hw_decoder);
	const char *cur_hw_norm = normalize_hw_decoder(ctx->hw_decoder);
	if (!str_eq(cfg_hw_norm, cur_hw_norm) ||
	    (cur_hw_norm == NULL && cfg->cpu_threads != ctx->cpu_threads)) {
		startup_diff.apply_decoder = true;
		startup_diff.dec_codec = ctx->codec;
		startup_diff.dec_fps = ctx->fps_preset;
		startup_diff.dec_hw_copy = bstrdup(ctx->hw_decoder ? ctx->hw_decoder : "none");
		startup_diff.dec_threads = ctx->cpu_threads;
	}
	if (ctx->disable_bitrate_downgrade != cfg->disable_bitrate_downgrade ||
	    (!ctx->disable_bitrate_downgrade &&
	     ctx->packet_loss_max_pct != cfg->packet_loss_max_pct)) {
		startup_diff.apply_loss = true;
		startup_diff.new_loss_max = compute_packet_loss_max_vals(
			ctx->disable_bitrate_downgrade, ctx->packet_loss_max_pct);
	}
	if (ctx->dump_raw != cfg->dump_raw ||
	    (ctx->dump_raw && !str_eq(ctx->dump_raw_path, cfg->dump_raw_path))) {
		startup_diff.apply_dump = true;
		startup_diff.dump_raw = ctx->dump_raw;
		startup_diff.dump_path_copy = bstrdup(ctx->dump_raw_path ? ctx->dump_raw_path : "");
	}
	chiaki_mutex_unlock(&ctx->state_mutex);
	apply_live_diff(ctx, &startup_diff);

	return true;
}

static void read_settings_locked(chiaki_obs_source_t *ctx, obs_data_t *settings)
{
	bfree(ctx->host);
	bfree(ctx->regist_key_str);
	bfree(ctx->morning_key_str);
	bfree(ctx->psn_account_id_str);
	bfree(ctx->hw_decoder);
	bfree(ctx->dump_raw_path);

	ctx->host = bstrdup(obs_data_get_string(settings, S_HOST));
	ctx->is_ps5 = obs_data_get_bool(settings, S_IS_PS5);
	ctx->regist_key_str = bstrdup(obs_data_get_string(settings, S_REGIST_KEY));
	ctx->morning_key_str = bstrdup(obs_data_get_string(settings, S_MORNING_KEY));
	ctx->psn_account_id_str = bstrdup(obs_data_get_string(settings, S_PSN_ACCOUNT_ID));
	ctx->resolution_preset = (int)obs_data_get_int(settings, S_RESOLUTION);
	ctx->fps_preset = (int)obs_data_get_int(settings, S_FPS);
	ctx->codec = (int)obs_data_get_int(settings, S_CODEC);
	ctx->bitrate_kbps = (int)obs_data_get_int(settings, S_BITRATE);
	ctx->hw_decoder = bstrdup(obs_data_get_string(settings, S_HW_DECODER));
	ctx->cpu_threads = (int)obs_data_get_int(settings, S_CPU_THREADS);
	ctx->wake_on_connect = obs_data_get_bool(settings, S_WAKE_ON_CONNECT);
	ctx->auto_connect = obs_data_get_bool(settings, S_AUTO_CONNECT);
	ctx->auto_reconnect = obs_data_get_bool(settings, S_AUTO_RECONNECT);
	ctx->reconnect_delay_sec = (int)obs_data_get_int(settings, S_RECONNECT_DELAY);
	if (ctx->reconnect_delay_sec < 2)
		ctx->reconnect_delay_sec = 2;
	ctx->enable_dualsense = obs_data_get_bool(settings, S_ENABLE_DUALSENSE);
	ctx->disable_bitrate_downgrade = obs_data_get_bool(settings, S_DISABLE_BITRATE_DOWNGRADE);
	ctx->packet_loss_max_pct = (int)obs_data_get_int(settings, S_PACKET_LOSS_MAX_PCT);
	ctx->disable_res_downgrade = obs_data_get_bool(settings, S_DISABLE_RES_DOWNGRADE);
	ctx->dump_raw = obs_data_get_bool(settings, S_DUMP_RAW);
	ctx->dump_raw_path = bstrdup(obs_data_get_string(settings, S_DUMP_RAW_PATH));
}

static void *reconnect_thread_func(void *data)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;
	chiaki_mutex_lock(&ctx->state_mutex);

	while (!ctx->destroying_source) {
		if (ctx->stop_requested) {
			ctx->stop_requested = false;
			ctx->restart_requested = false;
			ctx->session_stopping = true;
			chiaki_mutex_unlock(&ctx->state_mutex);
			stop_stream_worker(ctx);
			chiaki_mutex_lock(&ctx->state_mutex);
			ctx->session_stopping = false;
			continue;
		}

		bool has_cfg = is_cfg_connectable_locked(ctx);
		bool running = atomic_load(&ctx->running);
		bool connected = atomic_load(&ctx->connected);
		uint64_t now_ns = os_gettime_ns();

		/* Watchdog: recover automatically if peer goes completely silent while streaming */
		if (running && connected && ctx->auto_reconnect &&
		    atomic_load(&ctx->want_connected)) {
			uint64_t last_rx = (uint64_t)atomic_load(&ctx->last_rx_ns);
			if (last_rx != 0 && now_ns > last_rx &&
			    (now_ns - last_rx) >= 12000000000ULL) {
				chiaki_mutex_unlock(&ctx->state_mutex);
				blog(LOG_WARNING,
				     "[chiaki-obs] Stream silent for 12s (connection stalled); triggering auto-reconnect...");
				stop_stream_worker(ctx);
				atomic_store(&ctx->last_disconnect_ns,
					     (unsigned long long)os_gettime_ns());
				chiaki_mutex_lock(&ctx->state_mutex);
				if (atomic_load(&ctx->want_connected) && !ctx->stop_requested &&
				    !ctx->destroying_source) {
					ctx->in_use_retries_remaining = 8;
					ctx->restart_requested = true;
					ctx->restart_due_ns = 0;
				}
				continue;
			}
		}

		if (ctx->restart_requested && has_cfg && atomic_load(&ctx->want_connected)) {
			if (ctx->restart_due_ns != 0 && now_ns < ctx->restart_due_ns) {
				uint64_t rem_ms = (ctx->restart_due_ns - now_ns) / 1000000ULL;
				if (rem_ms > 500)
					rem_ms = 500;
				if (rem_ms < 25)
					rem_ms = 25;
				chiaki_cond_timedwait(&ctx->reconnect_cond, &ctx->state_mutex,
						      rem_ms);
				continue;
			}
			ctx->restart_requested = false;
			ctx->restart_due_ns = 0;
			ctx->session_stopping = false;
			ctx->session_cfg_dirty = false;
			bool allow_wake = ctx->wake_on_next_start;
			ctx->wake_on_next_start = false;
			ctx->worker_starting = true;
			chiaki_connect_cfg_t cfg = snapshot_cfg_locked(ctx);
			chiaki_mutex_unlock(&ctx->state_mutex);
			if (!start_stream_cfg(ctx, &cfg, allow_wake)) {
				atomic_store(&ctx->last_disconnect_ns,
					     (unsigned long long)os_gettime_ns());
			}
			free_connect_cfg(&cfg);
			chiaki_mutex_lock(&ctx->state_mutex);
			ctx->worker_starting = false;
			continue;
		}

		if (running) {
			chiaki_cond_timedwait(&ctx->reconnect_cond, &ctx->state_mutex, 500);
			continue;
		}

		int quit_reason = atomic_load(&ctx->last_quit_reason);
		if (quit_reason == CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_SHUTDOWN) {
			if (atomic_exchange(&ctx->want_connected, false)) {
				ctx->in_use_retries_remaining = 0;
				ctx->wake_on_next_start = false;
				blog(LOG_INFO,
				     "[chiaki-obs] Console shut down or entered Rest Mode; pausing auto-reconnect until manual Connect.");
			}
			chiaki_cond_wait(&ctx->reconnect_cond, &ctx->state_mutex);
			continue;
		}

		bool retry_in_use =
			(quit_reason == CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE) &&
			(ctx->in_use_retries_remaining > 0);

		if (!atomic_load(&ctx->want_connected) || !has_cfg ||
		    (!ctx->auto_reconnect && !retry_in_use)) {
			chiaki_cond_wait(&ctx->reconnect_cond, &ctx->state_mutex);
			continue;
		}

		uint64_t delay_ns = (uint64_t)ctx->reconnect_delay_sec * 1000000000ULL;
		if (retry_in_use && delay_ns > 1500000000ULL)
			delay_ns = 1500000000ULL;

		uint64_t last_ns = (uint64_t)atomic_load(&ctx->last_disconnect_ns);
		if (last_ns != 0 && now_ns >= last_ns && (now_ns - last_ns) < delay_ns) {
			uint64_t rem_ms = (delay_ns - (now_ns - last_ns)) / 1000000ULL;
			if (rem_ms > 500)
				rem_ms = 500;
			if (rem_ms < 50)
				rem_ms = 50;
			chiaki_cond_timedwait(&ctx->reconnect_cond, &ctx->state_mutex, rem_ms);
			continue;
		}

		if (retry_in_use)
			ctx->in_use_retries_remaining--;
		int in_use_left = ctx->in_use_retries_remaining;
		ctx->session_stopping = false;
		ctx->session_cfg_dirty = false;
		ctx->worker_starting = true;
		chiaki_connect_cfg_t cfg = snapshot_cfg_locked(ctx);
		chiaki_mutex_unlock(&ctx->state_mutex);
		if (retry_in_use) {
			blog(LOG_INFO,
			     "[chiaki-obs] Console still closing previous session (0x80108b10); retrying %s (%d retries left)...",
			     cfg.host, in_use_left);
		} else {
			blog(LOG_INFO, "[chiaki-obs] Auto-reconnecting to console %s...", cfg.host);
		}
		if (!start_stream_cfg(ctx, &cfg, false)) {
			atomic_store(&ctx->last_disconnect_ns,
				     (unsigned long long)os_gettime_ns());
		}
		free_connect_cfg(&cfg);
		chiaki_mutex_lock(&ctx->state_mutex);
		ctx->worker_starting = false;
	}

	chiaki_mutex_unlock(&ctx->state_mutex);
	return NULL;
}

static const char *chiaki_obs_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("ChiakiSourceName");
}

static void *chiaki_obs_create(obs_data_t *settings, obs_source_t *source)
{
	chiaki_obs_source_t *ctx = bzalloc(sizeof(chiaki_obs_source_t));
	ctx->source = source;
	chiaki_mutex_init(&ctx->state_mutex, false);
	chiaki_mutex_init(&ctx->session_ctrl_mutex, false);
	chiaki_mutex_init(&ctx->decoder_mutex, false);
	chiaki_mutex_init(&ctx->pace_mutex, false);
	chiaki_mutex_init(&ctx->dump_mutex, false);
	chiaki_cond_init(&ctx->reconnect_cond);
	chiaki_log_init(&ctx->log, CHIAKI_LOG_ERROR | CHIAKI_LOG_WARNING | CHIAKI_LOG_INFO,
			chiaki_obs_log_cb, ctx);

	chiaki_mutex_lock(&ctx->state_mutex);
	read_settings_locked(ctx, settings);
	bool low_lat = obs_data_get_bool(settings, S_LOW_LATENCY_AUDIO);
	if (ctx->auto_connect && is_cfg_connectable_locked(ctx)) {
		atomic_store(&ctx->want_connected, true);
		ctx->in_use_retries_remaining = 8;
		ctx->wake_on_next_start = true;
		ctx->restart_requested = true;
		ctx->restart_due_ns = 0;
	}
	chiaki_mutex_unlock(&ctx->state_mutex);

	apply_low_latency_audio(ctx, low_lat);

	if (chiaki_thread_create(&ctx->reconnect_thread, reconnect_thread_func, ctx) ==
	    CHIAKI_ERR_SUCCESS) {
		ctx->reconnect_thread_started = true;
		chiaki_thread_set_name(&ctx->reconnect_thread, "ChiakiOBSReconnect");
	}
	return ctx;
}

static void chiaki_obs_destroy(void *data)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;

	atomic_store(&ctx->destroying, true);
	chiaki_mutex_lock(&ctx->state_mutex);
	ctx->destroying_source = true;
	ctx->stop_requested = true;
	ctx->restart_requested = false;
	atomic_store(&ctx->want_connected, false);
	chiaki_cond_signal(&ctx->reconnect_cond);
	chiaki_mutex_unlock(&ctx->state_mutex);

	request_active_session_stop(ctx);

	if (ctx->reconnect_thread_started) {
		chiaki_thread_join(&ctx->reconnect_thread, NULL);
		ctx->reconnect_thread_started = false;
	}

	stop_stream_worker(ctx);

	bfree(ctx->host);
	bfree(ctx->regist_key_str);
	bfree(ctx->morning_key_str);
	bfree(ctx->psn_account_id_str);
	bfree(ctx->hw_decoder);
	bfree(ctx->dump_raw_path);

	chiaki_cond_fini(&ctx->reconnect_cond);
	chiaki_mutex_fini(&ctx->session_ctrl_mutex);
	chiaki_mutex_fini(&ctx->state_mutex);
	chiaki_mutex_fini(&ctx->decoder_mutex);
	chiaki_mutex_fini(&ctx->pace_mutex);
	chiaki_mutex_fini(&ctx->dump_mutex);
	bfree(ctx);
}

static void chiaki_obs_update(void *data, obs_data_t *settings)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;
	chiaki_mutex_lock(&ctx->state_mutex);

	bool was_running = atomic_load(&ctx->running);
	bool was_active = was_running || ctx->worker_starting ||
			  (atomic_load(&ctx->want_connected) &&
			   (ctx->restart_requested || ctx->auto_reconnect));

	bool needs_session_restart = settings_need_session_restart_locked(ctx, settings);
	chiaki_live_diff_t diff = build_live_diff_from_settings_locked(
		ctx, settings, was_running && !needs_session_restart);

	read_settings_locked(ctx, settings);

	bool connectable = is_cfg_connectable_locked(ctx);

	if (was_active && needs_session_restart) {
		if (connectable) {
			/* Coalesce rapid UI keystrokes/edits onto the background worker */
			ctx->session_cfg_dirty = true;
			ctx->restart_requested = true;
			ctx->restart_due_ns = os_gettime_ns() + 350000000ULL;
		} else {
			ctx->session_stopping = true;
			ctx->stop_requested = true;
			ctx->restart_requested = false;
		}
	}

	chiaki_cond_signal(&ctx->reconnect_cond);
	chiaki_mutex_unlock(&ctx->state_mutex);

	if (was_active && needs_session_restart && !connectable)
		request_active_session_stop(ctx);

	if (!needs_session_restart) {
		apply_live_diff(ctx, &diff);
	} else {
		if (diff.apply_low_latency)
			apply_low_latency_audio(ctx, diff.new_low_latency);
		free_live_diff(&diff);
	}
}

static void chiaki_obs_get_defaults(obs_data_t *defaults)
{
	obs_data_set_default_bool(defaults, S_IS_PS5, true);
	obs_data_set_default_int(defaults, S_RESOLUTION, CHIAKI_VIDEO_RESOLUTION_PRESET_1080p);
	obs_data_set_default_int(defaults, S_FPS, CHIAKI_VIDEO_FPS_PRESET_60);
	obs_data_set_default_int(defaults, S_CODEC, CHIAKI_CODEC_H265);
	obs_data_set_default_int(defaults, S_BITRATE, 30000);
	obs_data_set_default_string(defaults, S_HW_DECODER, "none");
	obs_data_set_default_int(defaults, S_CPU_THREADS, 0);
	obs_data_set_default_bool(defaults, S_WAKE_ON_CONNECT, false);
	obs_data_set_default_bool(defaults, S_AUTO_CONNECT, true);
	obs_data_set_default_bool(defaults, S_AUTO_RECONNECT, true);
	obs_data_set_default_int(defaults, S_RECONNECT_DELAY, 5);
	obs_data_set_default_bool(defaults, S_LOW_LATENCY_AUDIO, false);
	obs_data_set_default_bool(defaults, S_ENABLE_DUALSENSE, false);
	obs_data_set_default_bool(defaults, S_DISABLE_BITRATE_DOWNGRADE, false);
	obs_data_set_default_int(defaults, S_PACKET_LOSS_MAX_PCT, 5);
	obs_data_set_default_bool(defaults, S_DISABLE_RES_DOWNGRADE, false);
	obs_data_set_default_bool(defaults, S_DUMP_RAW, false);
}

typedef struct discover_ctx {
	char discovered_host[256];
	bool found;
	ChiakiMutex mutex;
	ChiakiCond cond;
} discover_ctx_t;

static void on_discover_host(ChiakiDiscoveryHost *host, void *user)
{
	discover_ctx_t *dctx = (discover_ctx_t *)user;
	if (!host || !host->host_addr)
		return;
	blog(LOG_INFO, "[chiaki-obs] Discovered %s (%s) at %s",
	     host->host_name ? host->host_name : "PlayStation",
	     chiaki_discovery_host_is_ps5(host) ? "PS5" : "PS4", host->host_addr);
	chiaki_mutex_lock(&dctx->mutex);
	if (!dctx->found) {
		snprintf(dctx->discovered_host, sizeof(dctx->discovered_host), "%s",
			 host->host_addr);
		dctx->found = true;
		chiaki_cond_signal(&dctx->cond);
	}
	chiaki_mutex_unlock(&dctx->mutex);
}

static bool btn_discover_cb(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;

	ChiakiDiscovery discovery;
	if (chiaki_discovery_init(&discovery, &ctx->log, AF_INET) != CHIAKI_ERR_SUCCESS)
		return false;

	discover_ctx_t dctx;
	memset(&dctx, 0, sizeof(dctx));
	chiaki_mutex_init(&dctx.mutex, false);
	chiaki_cond_init(&dctx.cond);

	ChiakiDiscoveryThread dthread;
	if (chiaki_discovery_thread_start_oneshot(&dthread, &discovery, on_discover_host, &dctx) ==
	    CHIAKI_ERR_SUCCESS) {
		struct sockaddr_in bcast;
		memset(&bcast, 0, sizeof(bcast));
		bcast.sin_family = AF_INET;
		bcast.sin_addr.s_addr = INADDR_BROADCAST;

		ChiakiDiscoveryPacket pkt_ps5 = {0};
		pkt_ps5.cmd = CHIAKI_DISCOVERY_CMD_SRCH;
		pkt_ps5.protocol_version = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS5;
		bcast.sin_port = htons(CHIAKI_DISCOVERY_PORT_PS5);
		chiaki_discovery_send(&discovery, &pkt_ps5, (struct sockaddr *)&bcast, sizeof(bcast));

		ChiakiDiscoveryPacket pkt_ps4 = {0};
		pkt_ps4.cmd = CHIAKI_DISCOVERY_CMD_SRCH;
		pkt_ps4.protocol_version = CHIAKI_DISCOVERY_PROTOCOL_VERSION_PS4;
		bcast.sin_port = htons(CHIAKI_DISCOVERY_PORT_PS4);
		chiaki_discovery_send(&discovery, &pkt_ps4, (struct sockaddr *)&bcast, sizeof(bcast));

		chiaki_mutex_lock(&dctx.mutex);
		if (!dctx.found)
			chiaki_cond_timedwait(&dctx.cond, &dctx.mutex, 1500);
		chiaki_mutex_unlock(&dctx.mutex);
		chiaki_discovery_thread_stop(&dthread);
	}
	chiaki_discovery_fini(&discovery);

	if (dctx.found) {
		obs_data_t *settings = obs_source_get_settings(ctx->source);
		obs_data_set_string(settings, S_HOST, dctx.discovered_host);
		obs_data_release(settings);
	}

	chiaki_cond_fini(&dctx.cond);
	chiaki_mutex_fini(&dctx.mutex);
	return dctx.found;
}

typedef struct regist_sync_ctx {
	bool done;
	bool success;
	ChiakiRegisteredHost host;
	ChiakiMutex mutex;
	ChiakiCond cond;
} regist_sync_ctx_t;

static void on_regist_event(ChiakiRegistEvent *event, void *user)
{
	regist_sync_ctx_t *rctx = (regist_sync_ctx_t *)user;
	chiaki_mutex_lock(&rctx->mutex);
	if (event->type == CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS && event->registered_host) {
		rctx->host = *event->registered_host;
		rctx->success = true;
	}
	rctx->done = true;
	chiaki_cond_signal(&rctx->cond);
	chiaki_mutex_unlock(&rctx->mutex);
}

static bool btn_register_cb(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;
	obs_data_t *settings = obs_source_get_settings(ctx->source);

	const char *host = obs_data_get_string(settings, S_HOST);
	const char *psn_id_b64 = obs_data_get_string(settings, S_PSN_ACCOUNT_ID);
	uint32_t pin = (uint32_t)obs_data_get_int(settings, S_REGIST_PIN);
	bool is_ps5 = obs_data_get_bool(settings, S_IS_PS5);

	if (!host || !host[0] || pin == 0) {
		blog(LOG_WARNING, "[chiaki-obs] Host and 8-digit PIN are required to register.");
		obs_data_release(settings);
		return false;
	}

	ChiakiRegistInfo rinfo;
	memset(&rinfo, 0, sizeof(rinfo));
	rinfo.target = is_ps5 ? CHIAKI_TARGET_PS5_1 : CHIAKI_TARGET_PS4_10;
	rinfo.host = host;
	rinfo.pin = pin;
	if (psn_id_b64 && psn_id_b64[0]) {
		size_t sz = sizeof(rinfo.psn_account_id);
		chiaki_base64_decode(psn_id_b64, strlen(psn_id_b64), rinfo.psn_account_id, &sz);
	}

	regist_sync_ctx_t rctx;
	memset(&rctx, 0, sizeof(rctx));
	chiaki_mutex_init(&rctx.mutex, false);
	chiaki_cond_init(&rctx.cond);

	ChiakiRegist regist;
	if (chiaki_regist_start(&regist, &ctx->log, &rinfo, on_regist_event, &rctx) ==
	    CHIAKI_ERR_SUCCESS) {
		chiaki_mutex_lock(&rctx.mutex);
		uint64_t wait_start = os_gettime_ns();
		while (!rctx.done && (os_gettime_ns() - wait_start) < 10000000000ULL)
			chiaki_cond_timedwait(&rctx.cond, &rctx.mutex, 250);
		bool timed_out = !rctx.done;
		chiaki_mutex_unlock(&rctx.mutex);
		if (timed_out) {
			blog(LOG_WARNING, "[chiaki-obs] Console registration timed out; cancelling.");
			chiaki_regist_stop(&regist);
		}
		chiaki_regist_fini(&regist);
	}

	bool updated = false;
	if (rctx.success) {
		char key_b64[64] = {0};
		char morning_b64[64] = {0};
		chiaki_base64_encode((const uint8_t *)rctx.host.rp_regist_key,
				     sizeof(rctx.host.rp_regist_key), key_b64, sizeof(key_b64));
		chiaki_base64_encode(rctx.host.rp_key, sizeof(rctx.host.rp_key), morning_b64,
				     sizeof(morning_b64));
		obs_data_set_string(settings, S_REGIST_KEY, key_b64);
		obs_data_set_string(settings, S_MORNING_KEY, morning_b64);
		blog(LOG_INFO, "[chiaki-obs] Registered console '%s' successfully!",
		     rctx.host.server_nickname);
		updated = true;
	} else {
		blog(LOG_ERROR, "[chiaki-obs] Console registration failed.");
	}

	chiaki_cond_fini(&rctx.cond);
	chiaki_mutex_fini(&rctx.mutex);
	obs_data_release(settings);
	return updated;
}

static bool is_hw_decoder_compatible(const char *hw_decoder_str, ChiakiCodec chiaki_codec);
static void populate_compatible_hw_decoders(obs_property_t *hw_prop, ChiakiCodec chiaki_codec);

#ifdef _WIN32

static bool read_reg_qbytearray(HKEY hKey, const wchar_t *name, uint8_t *out, size_t expected_len)
{
	BYTE buf[512];
	DWORD buf_bytes = sizeof(buf);
	DWORD type = 0;
	if (RegQueryValueExW(hKey, name, NULL, &type, buf, &buf_bytes) != ERROR_SUCCESS)
		return false;

	if (type == REG_BINARY && buf_bytes == expected_len) {
		memcpy(out, buf, expected_len);
		return true;
	}

	/* Qt6 QSettings writes QByteArray as UTF-16LE "@ByteArray(<chars>)" in REG_BINARY or REG_SZ */
	if (buf_bytes >= sizeof(wchar_t) * 12 && (buf_bytes % sizeof(wchar_t)) == 0) {
		const wchar_t *wstr = (const wchar_t *)buf;
		size_t wlen = buf_bytes / sizeof(wchar_t);
		while (wlen > 0 && wstr[wlen - 1] == L'\0')
			wlen--;
		const wchar_t prefix[] = L"@ByteArray(";
		size_t plen = 11;
		if (wlen == plen + expected_len + 1 &&
		    wcsncmp(wstr, prefix, plen) == 0 &&
		    wstr[wlen - 1] == L')') {
			for (size_t i = 0; i < expected_len; i++)
				out[i] = (uint8_t)(wstr[plen + i] & 0xFF);
			return true;
		}
	}
	return false;
}

static bool btn_import_chiaki_cb(obs_properties_t *props, obs_property_t *property, void *data)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;
	obs_data_t *settings = obs_source_get_settings(ctx->source);
	bool updated = false;
	bool imported_is_ps5 = true;

	HKEY hHostsRoot = NULL;
	HKEY hHostKey = NULL;
	if (RegOpenKeyExW(HKEY_CURRENT_USER,
			  L"Software\\Chiaki\\Chiaki\\registered_hosts", 0, KEY_READ,
			  &hHostsRoot) == ERROR_SUCCESS) {
		HKEY fallbackKey = NULL;
		for (DWORD idx = 0;; idx++) {
			wchar_t subname[64] = {0};
			DWORD sublen = sizeof(subname) / sizeof(subname[0]);
			if (RegEnumKeyExW(hHostsRoot, idx, subname, &sublen, NULL, NULL, NULL,
					  NULL) != ERROR_SUCCESS)
				break;
			HKEY cand = NULL;
			if (RegOpenKeyExW(hHostsRoot, subname, 0, KEY_READ, &cand) != ERROR_SUCCESS)
				continue;
			uint8_t test_key[CHIAKI_SESSION_AUTH_SIZE] = {0};
			if (!read_reg_qbytearray(cand, L"rp_regist_key", test_key,
						 sizeof(test_key))) {
				RegCloseKey(cand);
				continue;
			}
			DWORD cand_target = 0;
			DWORD tsz = sizeof(cand_target);
			bool cand_is_ps5 =
				(RegQueryValueExW(cand, L"target", NULL, NULL, (LPBYTE)&cand_target,
						  &tsz) == ERROR_SUCCESS) &&
				(cand_target >= CHIAKI_TARGET_PS5_UNKNOWN);
			if (cand_is_ps5) {
				hHostKey = cand;
				break;
			}
			if (!fallbackKey)
				fallbackKey = cand;
			else
				RegCloseKey(cand);
		}
		if (!hHostKey)
			hHostKey = fallbackKey;
		else if (fallbackKey)
			RegCloseKey(fallbackKey);
		RegCloseKey(hHostsRoot);
	}

	if (hHostKey) {
		uint8_t regist_key[CHIAKI_SESSION_AUTH_SIZE] = {0};
		if (read_reg_qbytearray(hHostKey, L"rp_regist_key", regist_key,
					sizeof(regist_key))) {
			char b64[64] = {0};
			chiaki_base64_encode(regist_key, sizeof(regist_key), b64, sizeof(b64));
			obs_data_set_string(settings, S_REGIST_KEY, b64);
			updated = true;
		}

		uint8_t rp_key[0x10] = {0};
		if (read_reg_qbytearray(hHostKey, L"rp_key", rp_key, sizeof(rp_key))) {
			char b64[64] = {0};
			chiaki_base64_encode(rp_key, sizeof(rp_key), b64, sizeof(b64));
			obs_data_set_string(settings, S_MORNING_KEY, b64);
			updated = true;
		}

		DWORD target = 0;
		DWORD sz = sizeof(target);
		if (RegQueryValueExW(hHostKey, L"target", NULL, NULL, (LPBYTE)&target, &sz) ==
		    ERROR_SUCCESS) {
			imported_is_ps5 = (target >= CHIAKI_TARGET_PS5_UNKNOWN);
			obs_data_set_bool(settings, S_IS_PS5, imported_is_ps5);
		}
		RegCloseKey(hHostKey);
	} else {
		blog(LOG_WARNING,
		     "[chiaki-obs] No registered_hosts found in HKCU\\Software\\Chiaki\\Chiaki");
	}

	HKEY hSettingsKey = NULL;
	if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Chiaki\\Chiaki\\settings", 0, KEY_READ,
			  &hSettingsKey) == ERROR_SUCCESS) {
		char buf[256] = {0};
		DWORD sz = sizeof(buf) - 1;
		if (RegQueryValueExA(hSettingsKey, "psn_account_id", NULL, NULL, (LPBYTE)buf,
				     &sz) == ERROR_SUCCESS &&
		    buf[0]) {
			obs_data_set_string(settings, S_PSN_ACCOUNT_ID, buf);
		}

		if (imported_is_ps5) {
			memset(buf, 0, sizeof(buf));
			sz = sizeof(buf) - 1;
			if (RegQueryValueExA(hSettingsKey, "codec_local_ps5", NULL, NULL,
					     (LPBYTE)buf, &sz) == ERROR_SUCCESS) {
				if (strcmp(buf, "h265_hdr") == 0)
					obs_data_set_int(settings, S_CODEC, CHIAKI_CODEC_H265_HDR);
				else if (strcmp(buf, "h265") == 0)
					obs_data_set_int(settings, S_CODEC, CHIAKI_CODEC_H265);
				else if (strcmp(buf, "h264") == 0)
					obs_data_set_int(settings, S_CODEC, CHIAKI_CODEC_H264);
			}
		} else {
			obs_data_set_int(settings, S_CODEC, CHIAKI_CODEC_H264);
		}

		DWORD dw = 0;
		const char *bitrate_key = imported_is_ps5 ? "bitrate_local_ps5" : "bitrate_local_ps4";
		sz = sizeof(dw);
		if (RegQueryValueExA(hSettingsKey, bitrate_key, NULL, NULL, (LPBYTE)&dw, &sz) ==
			    ERROR_SUCCESS &&
		    dw >= 2000) {
			obs_data_set_int(settings, S_BITRATE, dw);
		}

		const char *fps_key = imported_is_ps5 ? "fps_local_ps5" : "fps_local_ps4";
		sz = sizeof(dw);
		if (RegQueryValueExA(hSettingsKey, fps_key, NULL, NULL, (LPBYTE)&dw, &sz) ==
		    ERROR_SUCCESS) {
			if (dw == 30 || dw == 60)
				obs_data_set_int(settings, S_FPS, dw);
		}

		const char *res_key =
			imported_is_ps5 ? "resolution_local_ps5" : "resolution_local_ps4";
		memset(buf, 0, sizeof(buf));
		sz = sizeof(buf) - 1;
		if (RegQueryValueExA(hSettingsKey, res_key, NULL, NULL, (LPBYTE)buf, &sz) ==
		    ERROR_SUCCESS) {
			if (strcmp(buf, "1080p") == 0)
				obs_data_set_int(settings, S_RESOLUTION,
						 CHIAKI_VIDEO_RESOLUTION_PRESET_1080p);
			else if (strcmp(buf, "720p") == 0)
				obs_data_set_int(settings, S_RESOLUTION,
						 CHIAKI_VIDEO_RESOLUTION_PRESET_720p);
			else if (strcmp(buf, "540p") == 0)
				obs_data_set_int(settings, S_RESOLUTION,
						 CHIAKI_VIDEO_RESOLUTION_PRESET_540p);
			else if (strcmp(buf, "360p") == 0)
				obs_data_set_int(settings, S_RESOLUTION,
						 CHIAKI_VIDEO_RESOLUTION_PRESET_360p);
		}
		RegCloseKey(hSettingsKey);
	}

	ChiakiCodec imported_codec = (ChiakiCodec)obs_data_get_int(settings, S_CODEC);
	const char *cur_hw = obs_data_get_string(settings, S_HW_DECODER);
	if (cur_hw && cur_hw[0] && !is_hw_decoder_compatible(cur_hw, imported_codec)) {
		obs_data_set_string(settings, S_HW_DECODER, "none");
		updated = true;
	}

	if (props) {
		obs_property_t *hw = obs_properties_get(props, S_HW_DECODER);
		if (hw)
			populate_compatible_hw_decoders(hw, imported_codec);
		obs_property_t *ct = obs_properties_get(props, S_CPU_THREADS);
		if (ct)
			obs_property_set_enabled(
				ct, normalize_hw_decoder(obs_data_get_string(settings, S_HW_DECODER)) ==
					    NULL);
	}

	obs_data_release(settings);
	/* Also auto-discover console IP on LAN if currently empty */
	settings = obs_source_get_settings(ctx->source);
	const char *cur_host = obs_data_get_string(settings, S_HOST);
	bool need_discover = (!cur_host || !cur_host[0]);
	obs_data_release(settings);
	if (need_discover) {
		if (btn_discover_cb(props, property, data))
			updated = true;
	}

	settings = obs_source_get_settings(ctx->source);
	const char *final_host = obs_data_get_string(settings, S_HOST);
	bool host_still_empty = (!final_host || !final_host[0]);
	obs_data_release(settings);

	if (updated) {
		if (host_still_empty) {
			blog(LOG_WARNING,
			     "[chiaki-obs] Imported registration/settings from chiaki-ng registry, but Host IP is still empty (LAN discovery found no console — enter Host IP manually).");
		} else {
			blog(LOG_INFO, "[chiaki-obs] Imported settings from chiaki-ng registry!");
		}
	}
	return updated;
}
#endif

static bool btn_connect_cb(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;

	chiaki_mutex_lock(&ctx->state_mutex);
	obs_data_t *settings = obs_source_get_settings(ctx->source);
	bool was_running = atomic_load(&ctx->running);
	bool session_changed = settings_need_session_restart_locked(ctx, settings);
	if (session_changed)
		ctx->session_cfg_dirty = true;
	chiaki_live_diff_t diff = build_live_diff_from_settings_locked(
		ctx, settings, was_running && !session_changed);
	read_settings_locked(ctx, settings);
	obs_data_release(settings);

	if (!ctx->host || !ctx->host[0]) {
		atomic_store(&ctx->want_connected, false);
		ctx->restart_requested = false;
		chiaki_mutex_unlock(&ctx->state_mutex);
		free_live_diff(&diff);
		blog(LOG_WARNING, "[chiaki-obs] Host IP is empty, cannot connect.");
		return false;
	}

	uint8_t dummy_key[CHIAKI_SESSION_AUTH_SIZE];
	if (!decode_key_field(ctx->regist_key_str, dummy_key, sizeof(dummy_key))) {
		atomic_store(&ctx->want_connected, false);
		ctx->restart_requested = false;
		chiaki_mutex_unlock(&ctx->state_mutex);
		free_live_diff(&diff);
		blog(LOG_WARNING,
		     "[chiaki-obs] Registration key missing or invalid (expected 16-byte ASCII or Base64).");
		return false;
	}

	bool active_or_starting = atomic_load(&ctx->running) || ctx->worker_starting;
	bool stopping = ctx->session_stopping || ctx->stop_requested;
	atomic_store(&ctx->want_connected, true);
	ctx->stop_requested = false;
	ctx->in_use_retries_remaining = 8;

	if (active_or_starting && !stopping && !ctx->session_cfg_dirty) {
		blog(LOG_INFO,
		     "[chiaki-obs] Manual connect requested: session already connecting or connected.");
		chiaki_cond_signal(&ctx->reconnect_cond);
		chiaki_mutex_unlock(&ctx->state_mutex);
		apply_live_diff(ctx, &diff);
		return false;
	}

	bool apply_low_lat = diff.apply_low_latency;
	bool new_low_lat = diff.new_low_latency;
	free_live_diff(&diff);
	atomic_store(&ctx->last_quit_reason, CHIAKI_QUIT_REASON_NONE);
	ctx->session_cfg_dirty = false;
	ctx->wake_on_next_start = true;
	ctx->restart_requested = true;
	ctx->restart_due_ns = 0;
	chiaki_cond_signal(&ctx->reconnect_cond);
	chiaki_mutex_unlock(&ctx->state_mutex);

	if (apply_low_lat)
		apply_low_latency_audio(ctx, new_low_lat);

	blog(LOG_INFO, "[chiaki-obs] Manual connect requested.");
	request_active_session_stop(ctx);
	return false;
}

static bool btn_disconnect_cb(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;
	chiaki_mutex_lock(&ctx->state_mutex);
	atomic_store(&ctx->want_connected, false);
	ctx->session_stopping = true;
	ctx->stop_requested = true;
	ctx->restart_requested = false;
	ctx->restart_due_ns = 0;
	ctx->session_cfg_dirty = false;
	ctx->wake_on_next_start = false;
	ctx->in_use_retries_remaining = 0;
	atomic_store(&ctx->last_quit_reason, CHIAKI_QUIT_REASON_NONE);
	chiaki_cond_signal(&ctx->reconnect_cond);
	chiaki_mutex_unlock(&ctx->state_mutex);

	blog(LOG_INFO, "[chiaki-obs] Manual disconnect requested.");
	request_active_session_stop(ctx);
	return false;
}

static const char *hw_device_display_name(enum AVHWDeviceType type)
{
	const char *n = av_hwdevice_get_type_name(type);
	if (!n)
		return "Unknown";

	static const struct {
		const char *hw_name;
		const char *display_name;
	} hw_names[] = {
		{"cuda", "CUDA / NVDEC"},
		{"d3d11va", "D3D11VA (Direct3D 11)"},
		{"d3d12va", "D3D12VA (Direct3D 12)"},
		{"dxva2", "DXVA2 (Direct3D 9)"},
		{"vulkan", "Vulkan Video"},
		{"vaapi", "VA-API"},
		{"qsv", "Intel Quick Sync (QSV)"},
		{"videotoolbox", "VideoToolbox"},
		{"mediacodec", "MediaCodec"},
	};
	for (size_t i = 0; i < sizeof(hw_names) / sizeof(hw_names[0]); i++) {
		if (strcmp(n, hw_names[i].hw_name) == 0)
			return hw_names[i].display_name;
	}
	return n;
}

static bool test_hw_decoder_device(const AVCodec *codec, enum AVHWDeviceType type)
{
	bool has_cfg = false;
	for (int i = 0;; i++) {
		const AVCodecHWConfig *cfg = avcodec_get_hw_config(codec, i);
		if (!cfg)
			break;
		if ((cfg->methods & AV_CODEC_HW_CONFIG_METHOD_HW_DEVICE_CTX) &&
		    cfg->device_type == type) {
			has_cfg = true;
			break;
		}
	}
	if (!has_cfg)
		return false;

	AVBufferRef *dev_ctx = NULL;
	if (av_hwdevice_ctx_create(&dev_ctx, type, NULL, NULL, 0) < 0)
		return false;

	AVCodecContext *av_ctx = avcodec_alloc_context3(codec);
	bool ok = false;
	if (av_ctx) {
		av_ctx->hw_device_ctx = av_buffer_ref(dev_ctx);
		if (avcodec_open2(av_ctx, codec, NULL) >= 0)
			ok = true;
		avcodec_free_context(&av_ctx);
	}
	av_buffer_unref(&dev_ctx);
	return ok;
}

static bool is_hw_decoder_compatible(const char *hw_decoder_str, ChiakiCodec chiaki_codec)
{
	const char *hw_name = normalize_hw_decoder(hw_decoder_str);
	if (!hw_name)
		return true;

	enum AVCodecID cid =
		(chiaki_codec == CHIAKI_CODEC_H264) ? AV_CODEC_ID_H264 : AV_CODEC_ID_H265;
	const AVCodec *codec = avcodec_find_decoder(cid);
	if (!codec)
		return false;

	enum AVHWDeviceType type = av_hwdevice_find_type_by_name(hw_name);
	if (type == AV_HWDEVICE_TYPE_NONE)
		return false;
	return test_hw_decoder_device(codec, type);
}

static void populate_compatible_hw_decoders(obs_property_t *hw_prop, ChiakiCodec chiaki_codec)
{
	obs_property_list_clear(hw_prop);
	obs_property_list_add_string(hw_prop, "Software (CPU YUV)", "none");

	enum AVCodecID cid =
		(chiaki_codec == CHIAKI_CODEC_H264) ? AV_CODEC_ID_H264 : AV_CODEC_ID_H265;
	const AVCodec *codec = avcodec_find_decoder(cid);
	if (!codec)
		return;

	enum AVHWDeviceType type = AV_HWDEVICE_TYPE_NONE;
	while ((type = av_hwdevice_iterate_types(type)) != AV_HWDEVICE_TYPE_NONE) {
		const char *type_name = av_hwdevice_get_type_name(type);
		if (!type_name)
			continue;
		if (test_hw_decoder_device(codec, type)) {
			obs_property_list_add_string(hw_prop, hw_device_display_name(type),
						     type_name);
		}
	}
}

static bool on_hw_decoder_changed(obs_properties_t *props, obs_property_t *property,
				  obs_data_t *settings);

static bool on_codec_changed(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	obs_property_t *hw = obs_properties_get(props, S_HW_DECODER);
	if (!hw)
		return false;
	ChiakiCodec codec = (ChiakiCodec)obs_data_get_int(settings, S_CODEC);
	populate_compatible_hw_decoders(hw, codec);
	const char *cur_hw = obs_data_get_string(settings, S_HW_DECODER);
	if (cur_hw && cur_hw[0] && !is_hw_decoder_compatible(cur_hw, codec))
		obs_data_set_string(settings, S_HW_DECODER, "none");
	on_hw_decoder_changed(props, hw, settings);
	return true;
}

static bool on_disable_bitrate_downgrade_changed(obs_properties_t *props,
						   obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	obs_property_t *loss_pct = obs_properties_get(props, S_PACKET_LOSS_MAX_PCT);
	if (loss_pct) {
		bool disabled = obs_data_get_bool(settings, S_DISABLE_BITRATE_DOWNGRADE);
		obs_property_set_enabled(loss_pct, !disabled);
	}
	return true;
}

static bool on_hw_decoder_changed(obs_properties_t *props, obs_property_t *property,
				  obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	obs_property_t *cpu_threads = obs_properties_get(props, S_CPU_THREADS);
	if (cpu_threads) {
		const char *hw = obs_data_get_string(settings, S_HW_DECODER);
		obs_property_set_enabled(cpu_threads, normalize_hw_decoder(hw) == NULL);
	}
	return true;
}

static bool on_auto_reconnect_changed(obs_properties_t *props, obs_property_t *property,
				      obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	obs_property_t *delay = obs_properties_get(props, S_RECONNECT_DELAY);
	if (delay) {
		obs_property_set_enabled(delay, obs_data_get_bool(settings, S_AUTO_RECONNECT));
	}
	return true;
}

static obs_properties_t *chiaki_obs_get_properties(void *data)
{
	chiaki_obs_source_t *ctx = (chiaki_obs_source_t *)data;
	obs_properties_t *props = obs_properties_create();

	static const struct {
		const char *prop_name;
		const char *tip_key;
	} prop_tips[] = {
#ifdef _WIN32
		{"import_chiaki_btn", "ImportChiakiTip"},
#endif
		{S_HOST, "HostTip"},
		{"discover_btn", "DiscoverTip"},
		{S_IS_PS5, "IsPS5Tip"},
		{S_REGIST_KEY, "RegistKeyTip"},
		{S_MORNING_KEY, "MorningKeyTip"},
		{S_PSN_ACCOUNT_ID, "PsnAccountIdTip"},
		{S_REGIST_PIN, "RegistPinTip"},
		{"register_btn", "RegisterTip"},
		{S_RESOLUTION, "ResolutionTip"},
		{S_FPS, "FPSTip"},
		{S_CODEC, "CodecTip"},
		{S_BITRATE, "BitrateTip"},
		{S_HW_DECODER, "HwDecoderTip"},
		{S_CPU_THREADS, "CpuThreadsTip"},
		{S_WAKE_ON_CONNECT, "WakeOnConnectTip"},
		{S_AUTO_CONNECT, "AutoConnectTip"},
		{S_AUTO_RECONNECT, "AutoReconnectTip"},
		{S_RECONNECT_DELAY, "ReconnectDelayTip"},
		{S_LOW_LATENCY_AUDIO, "LowLatencyAudioTip"},
		{S_ENABLE_DUALSENSE, "EnableDualSenseTip"},
		{S_DISABLE_BITRATE_DOWNGRADE, "DisableBitrateDowngradeTip"},
		{S_PACKET_LOSS_MAX_PCT, "PacketLossMaxPctTip"},
		{S_DISABLE_RES_DOWNGRADE, "DisableResDowngradeTip"},
		{S_DUMP_RAW, "DumpRawBitstreamTip"},
		{S_DUMP_RAW_PATH, "DumpRawPathTip"},
		{"connect_btn", "ConnectTip"},
		{"disconnect_btn", "DisconnectTip"},
	};

#ifdef _WIN32
	obs_properties_add_button2(props, "import_chiaki_btn",
				   obs_module_text("ImportChiakiButton"), btn_import_chiaki_cb, NULL);
#endif

	obs_properties_add_text(props, S_HOST, obs_module_text("Host"), OBS_TEXT_DEFAULT);
	obs_properties_add_button2(props, "discover_btn", obs_module_text("DiscoverButton"),
				   btn_discover_cb, NULL);
	obs_properties_add_bool(props, S_IS_PS5, obs_module_text("IsPS5"));

	obs_properties_add_text(props, S_REGIST_KEY, obs_module_text("RegistKey"),
				OBS_TEXT_PASSWORD);
	obs_properties_add_text(props, S_MORNING_KEY, obs_module_text("MorningKey"),
				OBS_TEXT_PASSWORD);
	obs_properties_add_text(props, S_PSN_ACCOUNT_ID, obs_module_text("PsnAccountId"),
				OBS_TEXT_DEFAULT);
	obs_properties_add_int(props, S_REGIST_PIN, obs_module_text("RegistPin"), 0, 99999999, 1);
	obs_properties_add_button2(props, "register_btn", obs_module_text("RegisterButton"),
				   btn_register_cb, NULL);

	obs_property_t *res = obs_properties_add_list(
		props, S_RESOLUTION, obs_module_text("Resolution"), OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(res, "1080p (1920x1080)", CHIAKI_VIDEO_RESOLUTION_PRESET_1080p);
	obs_property_list_add_int(res, "720p (1280x720)", CHIAKI_VIDEO_RESOLUTION_PRESET_720p);
	obs_property_list_add_int(res, "540p (960x540)", CHIAKI_VIDEO_RESOLUTION_PRESET_540p);
	obs_property_list_add_int(res, "360p (640x360)", CHIAKI_VIDEO_RESOLUTION_PRESET_360p);

	obs_property_t *fps = obs_properties_add_list(props, S_FPS, obs_module_text("FPS"),
						      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(fps, "60 fps", CHIAKI_VIDEO_FPS_PRESET_60);
	obs_property_list_add_int(fps, "30 fps", CHIAKI_VIDEO_FPS_PRESET_30);

	obs_property_t *codec = obs_properties_add_list(props, S_CODEC, obs_module_text("Codec"),
							OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(codec, "H.265 / HEVC (PS5)", CHIAKI_CODEC_H265);
	obs_property_list_add_int(codec, "H.265 / HEVC HDR (10-bit)", CHIAKI_CODEC_H265_HDR);
	obs_property_list_add_int(codec, "H.264 / AVC", CHIAKI_CODEC_H264);
	obs_property_set_modified_callback(codec, on_codec_changed);

	obs_properties_add_int(props, S_BITRATE, obs_module_text("Bitrate"), 2000,
			       CHIAKI_OBS_MAX_BITRATE_KBPS, 1000);

	obs_property_t *hw = obs_properties_add_list(
		props, S_HW_DECODER, obs_module_text("HwDecoder"), OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_STRING);
	ChiakiCodec active_codec = ctx ? (ChiakiCodec)ctx->codec : CHIAKI_CODEC_H265;
	populate_compatible_hw_decoders(hw, active_codec);
	obs_property_set_modified_callback(hw, on_hw_decoder_changed);

	obs_property_t *cpu_threads = obs_properties_add_list(
		props, S_CPU_THREADS, obs_module_text("CpuThreads"), OBS_COMBO_TYPE_LIST,
		OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(cpu_threads, "Auto (All CPU Cores — Recommended)", 0);
	obs_property_list_add_int(cpu_threads, "1 Thread (Lowest Latency)", 1);
	obs_property_list_add_int(cpu_threads, "2 Threads", 2);
	obs_property_list_add_int(cpu_threads, "4 Threads", 4);
	obs_property_list_add_int(cpu_threads, "8 Threads", 8);
	if (ctx && normalize_hw_decoder(ctx->hw_decoder) != NULL)
		obs_property_set_enabled(cpu_threads, false);

	obs_properties_add_bool(props, S_WAKE_ON_CONNECT, obs_module_text("WakeOnConnect"));
	obs_properties_add_bool(props, S_AUTO_CONNECT, obs_module_text("AutoConnect"));

	obs_property_t *auto_reconn = obs_properties_add_bool(
		props, S_AUTO_RECONNECT, obs_module_text("AutoReconnect"));
	obs_property_set_modified_callback(auto_reconn, on_auto_reconnect_changed);

	obs_property_t *reconn_delay = obs_properties_add_int_slider(
		props, S_RECONNECT_DELAY, obs_module_text("ReconnectDelay"), 2, 60, 1);
	if (ctx && !ctx->auto_reconnect)
		obs_property_set_enabled(reconn_delay, false);

	obs_properties_add_bool(props, S_LOW_LATENCY_AUDIO, obs_module_text("LowLatencyAudio"));
	obs_properties_add_bool(props, S_ENABLE_DUALSENSE, obs_module_text("EnableDualSense"));

	obs_property_t *no_bitrate_drop = obs_properties_add_bool(
		props, S_DISABLE_BITRATE_DOWNGRADE, obs_module_text("DisableBitrateDowngrade"));
	obs_property_set_modified_callback(no_bitrate_drop, on_disable_bitrate_downgrade_changed);

	obs_property_t *loss_pct = obs_properties_add_int_slider(
		props, S_PACKET_LOSS_MAX_PCT, obs_module_text("PacketLossMaxPct"), 0, 100, 1);
	if (ctx && ctx->disable_bitrate_downgrade)
		obs_property_set_enabled(loss_pct, false);

	obs_properties_add_bool(props, S_DISABLE_RES_DOWNGRADE,
				obs_module_text("DisableResDowngrade"));

	obs_properties_add_bool(props, S_DUMP_RAW, obs_module_text("DumpRawBitstream"));
	obs_properties_add_path(props, S_DUMP_RAW_PATH, obs_module_text("DumpRawPath"),
				OBS_PATH_FILE_SAVE,
				"Raw Video Bitstream (*.h265 *.h264);;All Files (*.*)", NULL);

	obs_properties_add_button2(props, "connect_btn", obs_module_text("ConnectButton"),
				   btn_connect_cb, NULL);
	obs_properties_add_button2(props, "disconnect_btn", obs_module_text("DisconnectButton"),
				   btn_disconnect_cb, NULL);

	for (size_t i = 0; i < sizeof(prop_tips) / sizeof(prop_tips[0]); i++) {
		obs_property_t *p = obs_properties_get(props, prop_tips[i].prop_name);
		if (p)
			obs_property_set_long_description(p, obs_module_text(prop_tips[i].tip_key));
	}

	return props;
}

static struct obs_source_info chiaki_obs_source_info = {
	.id = "chiaki_obs_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = chiaki_obs_get_name,
	.create = chiaki_obs_create,
	.destroy = chiaki_obs_destroy,
	.update = chiaki_obs_update,
	.video_tick = chiaki_obs_video_tick,
	.get_defaults = chiaki_obs_get_defaults,
	.get_properties = chiaki_obs_get_properties,
};

/* Hidden backwards-compatibility alias for scenes created with v0.1 */
static struct obs_source_info chiaki_obs_legacy_source_info = {
	.id = "chiaki_ng_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE |
			OBS_SOURCE_CAP_OBSOLETE,
	.get_name = chiaki_obs_get_name,
	.create = chiaki_obs_create,
	.destroy = chiaki_obs_destroy,
	.update = chiaki_obs_update,
	.video_tick = chiaki_obs_video_tick,
	.get_defaults = chiaki_obs_get_defaults,
	.get_properties = chiaki_obs_get_properties,
};

bool obs_module_load(void)
{
	ChiakiErrorCode err = chiaki_lib_init();
	if (err != CHIAKI_ERR_SUCCESS) {
		blog(LOG_ERROR, "[chiaki-obs] chiaki_lib_init() failed: %s",
		     chiaki_error_string(err));
		return false;
	}
	obs_register_source(&chiaki_obs_source_info);
	obs_register_source(&chiaki_obs_legacy_source_info);
	blog(LOG_INFO, "[chiaki-obs] Loaded PlayStation Remote Play direct capture plugin");
	return true;
}

void obs_module_unload(void)
{
	blog(LOG_INFO, "[chiaki-obs] Unloaded");
}
