// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#include "VpxCodec.h"

#include "VideoFragmentation.h"

#include <vpx/vp8cx.h>
#include <vpx/vp8dx.h>
#include <vpx/vpx_decoder.h>
#include <vpx/vpx_encoder.h>

#ifdef USE_H264
// Only for the decoded-frame colour conversion - the same libswscale H264Decoder already uses, so a
// build with H.264 support has it already and a build without one falls back to the loop below.
extern "C" {
#	include <libavutil/mem.h>
#	include <libavutil/macros.h>
#	include <libswscale/swscale.h>
}
#endif

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>

/// The memory VP9 decodes into, handed to libvpx through its frame buffer callbacks.
///
/// Left to itself libvpx allocates for whatever size a frame's header declares as soon as it has read
/// it - before the frame is decoded, before any picture comes out to be checked - and keeps the buffers
/// for later frames to refer to. The check before decoding reads only the first frame of a packet, so a
/// few bytes of a later one could hold a viewer's decoder at hundreds of megabytes. Here a buffer bigger
/// than any picture this client shows is refused, and the frame fails to decode instead.
///
/// Otherwise this does what libvpx's own pool does (vp9_frame_buffers.c): buffers are zeroed when
/// allocated, which libvpx requires, and kept for reuse until the decoder is destroyed.
struct VpxFrameBufferPool {
	/// What a MAX_DECODED_FRAME_WIDTH by MAX_DECODED_FRAME_HEIGHT 4:2:0 picture takes in libvpx's layout,
	/// with the widest border it uses anywhere (160 pixels; the decoder's own is 32) and its alignment,
	/// doubled so that a change in that layout cannot turn away a picture this client would show.
	static constexpr std::size_t MAX_BYTES = 2 * (std::size_t{ MAX_DECODED_FRAME_WIDTH } + 2 * 160 + 32)
											 * (std::size_t{ MAX_DECODED_FRAME_HEIGHT } + 2 * 160 + 8) * 3 / 2;

	struct Buffer {
		void *data       = nullptr;
		std::size_t size = 0;
		bool inUse       = false;
	};

	/// As many as libvpx's own pool has; the decoder holds at most 15 at once. A fixed array, because
	/// libvpx keeps pointers into it.
	std::array< Buffer, 16 > buffers;

	VpxFrameBufferPool()                                      = default;
	VpxFrameBufferPool(const VpxFrameBufferPool &)            = delete;
	VpxFrameBufferPool &operator=(const VpxFrameBufferPool &) = delete;

	~VpxFrameBufferPool() {
		for (Buffer &buffer : buffers) {
			std::free(buffer.data);
		}
	}

	static int get(void *priv, std::size_t minSize, vpx_codec_frame_buffer_t *fb) {
		if (minSize > MAX_BYTES) {
			return -1;
		}

		for (Buffer &buffer : static_cast< VpxFrameBufferPool * >(priv)->buffers) {
			if (buffer.inUse) {
				continue;
			}

			if (buffer.size < minSize) {
				std::free(buffer.data);
				buffer.data = std::calloc(1, minSize);
				buffer.size = buffer.data ? minSize : 0;

				if (!buffer.data) {
					return -1;
				}
			}

			buffer.inUse = true;
			fb->data     = static_cast< std::uint8_t * >(buffer.data);
			fb->size     = buffer.size;
			fb->priv     = &buffer;

			return 0;
		}

		return -1;
	}

	static int release(void *, vpx_codec_frame_buffer_t *fb) {
		if (auto *buffer = static_cast< Buffer * >(fb->priv)) {
			buffer->inUse = false;
		}
		fb->priv = nullptr;

		return 0;
	}
};

namespace {

/// Both codecs work in 4:2:0, so both dimensions must be even.
int roundDownToEven(int value) {
	return value & ~1;
}

/// Encoder/decoder threads: half the cores, between 1 and 4. VP9 at 1080p encodes in about 4-8 ms per
/// frame on 4 threads, against about twice that on one; more threads gain little at this size.
unsigned int codecThreads() {
	const unsigned int cores = std::max(1u, std::thread::hardware_concurrency());
	return std::clamp(cores / 2, 1u, 4u);
}

vpx_codec_iface_t *encoderInterface(VpxCodec codec) {
	return codec == VpxCodec::VP9 ? vpx_codec_vp9_cx() : vpx_codec_vp8_cx();
}

vpx_codec_iface_t *decoderInterface(VpxCodec codec) {
	return codec == VpxCodec::VP9 ? vpx_codec_vp9_dx() : vpx_codec_vp8_dx();
}

/// BT.601 full-range RGB to I420. Written out rather than pulled from libyuv because one more
/// dependency for one colour conversion is a poor trade, and this is not the expensive part of encoding.
///
/// Full range, not studio range: a shared desktop is mostly pure black and pure white, and those are
/// exactly the two values studio range cannot carry. i420ToRgb() below is its inverse and must agree
/// with it - see the swscale version, where saying so is the whole difficulty.
void rgbToI420(const QImage &source, vpx_image_t *destination) {
	const int width  = static_cast< int >(destination->d_w);
	const int height = static_cast< int >(destination->d_h);

	unsigned char *yPlane = destination->planes[VPX_PLANE_Y];
	unsigned char *uPlane = destination->planes[VPX_PLANE_U];
	unsigned char *vPlane = destination->planes[VPX_PLANE_V];

	for (int y = 0; y < height; ++y) {
		const QRgb *scan = reinterpret_cast< const QRgb * >(source.constScanLine(y));

		for (int x = 0; x < width; ++x) {
			const int r = qRed(scan[x]);
			const int g = qGreen(scan[x]);
			const int b = qBlue(scan[x]);

			yPlane[y * destination->stride[VPX_PLANE_Y] + x] =
				static_cast< unsigned char >(std::clamp((77 * r + 150 * g + 29 * b) >> 8, 0, 255));
		}
	}

	// Chroma is subsampled by averaging each 2x2 block, which is what 4:2:0 means and avoids the
	// aliasing that point-sampling one corner would produce.
	for (int y = 0; y + 1 < height; y += 2) {
		const QRgb *top    = reinterpret_cast< const QRgb * >(source.constScanLine(y));
		const QRgb *bottom = reinterpret_cast< const QRgb * >(source.constScanLine(y + 1));

		for (int x = 0; x + 1 < width; x += 2) {
			const int r = (qRed(top[x]) + qRed(top[x + 1]) + qRed(bottom[x]) + qRed(bottom[x + 1])) / 4;
			const int g = (qGreen(top[x]) + qGreen(top[x + 1]) + qGreen(bottom[x]) + qGreen(bottom[x + 1])) / 4;
			const int b = (qBlue(top[x]) + qBlue(top[x + 1]) + qBlue(bottom[x]) + qBlue(bottom[x + 1])) / 4;

			const int u = ((-43 * r - 85 * g + 128 * b) >> 8) + 128;
			const int v = ((128 * r - 107 * g - 21 * b) >> 8) + 128;

			uPlane[(y / 2) * destination->stride[VPX_PLANE_U] + (x / 2)] =
				static_cast< unsigned char >(std::clamp(u, 0, 255));
			vPlane[(y / 2) * destination->stride[VPX_PLANE_V] + (x / 2)] =
				static_cast< unsigned char >(std::clamp(v, 0, 255));
		}
	}
}

/// I420 to RGB32, a pixel at a time.
///
/// Kept as the fallback for builds without FFmpeg (-Dh264=OFF), where there is no libswscale to use.
/// At 1080p this costs several milliseconds per frame, which is why it is not the path taken when
/// swscale is available: see i420ToRgbSwscale().
QImage i420ToRgbScalar(const vpx_image_t *source) {
	const int width  = static_cast< int >(source->d_w);
	const int height = static_cast< int >(source->d_h);

	QImage image(width, height, QImage::Format_RGB32);

	// A QImage whose allocation failed is null, and scanLine() on a null image returns nullptr without
	// asserting in a release build. The loop below is bounded by the frame's height rather than by the
	// image, so it would have written a whole frame through a null pointer. Both swscale failure paths
	// fall back into this function, which is how an allocation failure reached it.
	if (image.isNull()) {
		return image;
	}

	for (int y = 0; y < height; ++y) {
		QRgb *scan = reinterpret_cast< QRgb * >(image.scanLine(y));

		const unsigned char *yRow = source->planes[VPX_PLANE_Y] + y * source->stride[VPX_PLANE_Y];
		const unsigned char *uRow = source->planes[VPX_PLANE_U] + (y / 2) * source->stride[VPX_PLANE_U];
		const unsigned char *vRow = source->planes[VPX_PLANE_V] + (y / 2) * source->stride[VPX_PLANE_V];

		for (int x = 0; x < width; ++x) {
			const int luma = yRow[x];
			const int cb   = uRow[x / 2] - 128;
			const int cr   = vRow[x / 2] - 128;

			const int r = luma + ((91881 * cr) >> 16);
			const int g = luma - ((22554 * cb + 46802 * cr) >> 16);
			const int b = luma + ((116130 * cb) >> 16);

			scan[x] = qRgb(std::clamp(r, 0, 255), std::clamp(g, 0, 255), std::clamp(b, 0, 255));
		}
	}

	return image;
}

#ifdef USE_H264
/// Frees a converted picture's pixels once the last QImage sharing them is gone.
void freePicture(void *pixels) {
	av_free(pixels);
}

/// I420 to RGB32 through libswscale, which is the same conversion i420ToRgbScalar() performs and
/// several times faster, because swscale's is vectorised and that loop is not. Measured on a Ryzen
/// 7 5800X at 1080p: 7.3 ms for the loop against 1.1 ms here.
///
/// Available only in a build with FFmpeg, which is what -Dh264=ON already brings; libswscale is not
/// a new dependency, it is one the H.264 decoder in this same client already uses for exactly this.
///
/// **The range has to be stated.** rgbToI420() above writes full-range BT.601, and swscale's default
/// for YUV input is studio range, so without sws_setColorspaceDetails every frame comes back with
/// black lifted to 16 and white crushed to 235. On a shared text editor that is immediately visible
/// as grey text on a grey page, and it is the one way this change can go wrong quietly.
///
/// @param cache A context kept across calls; built on the first frame and whenever the size changes.
/// @param configured The context whose range has already been set, so the setting happens once per
///   context. sws_setColorspaceDetails() rebuilds the conversion tables, which is not something to do
///   on every frame of a path that exists to be fast.
/// @param unusable Set when libswscale refuses, so the caller stops asking. Retrying per frame would
///   mean building a context and attempting a configuration before each scalar conversion, which is
///   slower than never having tried.
QImage i420ToRgbSwscale(const vpx_image_t *source, SwsContext *&cache, SwsContext *&configured, bool &unusable) {
	const int width  = static_cast< int >(source->d_w);
	const int height = static_cast< int >(source->d_h);

	// sws_getCachedContext() returns the same context when the parameters are unchanged and a fresh one
	// when they are not, so comparing the pointer is how a size change is noticed.
	//
	// The scaling flag is inert here and SWS_POINT is only a statement of intent: source and
	// destination are the same size, so libswscale uses its unscaled YUV-to-RGB converter and never
	// consults the scaler.
	//
	// SWS_BITEXACT is the flag that matters, and SWS_ACCURATE_RND on its own does nothing. The
	// default rounding is cheap and slightly biased, and a bias shows up in a round trip as a
	// systematic error that no amount of averaging removes.
	//
	// Measured by calling this exact sequence against libswscale on a still frame of screen content,
	// with no encoder in the loop, as RGB PSNR against the original: 47.49 dB for the hand-written
	// loop this replaces, 47.29 dB for libswscale with SWS_POINT alone, 49.59 dB with these flags.
	//
	// Those numbers were measured twice. The first attempt isolated the flags with the ffmpeg
	// command-line tool instead, which reported that accurate rounding recovered ten decibels - a
	// figure the pipeline then refused to reproduce, because `-vf scale` is not the call sequence
	// above and was not measuring the same thing. A convenient tool is not the code under test.
	//
	// Update: SWS_BITEXACT turned out to disable that unscaled vectorised converter altogether and route
	// every frame through the generic scalar path (yuv2rgbx32_1_1_c), which profiled as the decode
	// thread's largest cost. Measured with the bundled libswscale at 2560x1440: 4.84 ms per frame with
	// these flags, 0.58 ms with SWS_POINT alone, max difference 2/255 (48.9 dB against the bit-exact
	// output), full range still exact at both ends. An eightfold speed-up is worth 2 dB nobody can see.
	cache = sws_getCachedContext(cache, width, height, AV_PIX_FMT_YUV420P, width, height, AV_PIX_FMT_BGRA,
								 SWS_POINT, nullptr, nullptr, nullptr);

	if (!cache) {
		unusable = true;
		return i420ToRgbScalar(source);
	}

	if (configured != cache) {
		int *inverseTable    = nullptr;
		int *table           = nullptr;
		int sourceRange      = 0;
		int destinationRange = 0;
		int brightness       = 0;
		int contrast         = 0;
		int saturation       = 0;

		// Read back before writing, so that only the two ranges change and swscale's own brightness,
		// contrast and saturation are put back exactly as they were. The two tables are read and
		// ignored: the coefficients below replace them, and the call has no way to say "leave these
		// alone".
		if (sws_getColorspaceDetails(cache, &inverseTable, &sourceRange, &table, &destinationRange, &brightness,
									 &contrast, &saturation)
			< 0) {
			unusable = true;
			return i420ToRgbScalar(source);
		}

		const int *coefficients = sws_getCoefficients(SWS_CS_ITU601);

		if (sws_setColorspaceDetails(cache, coefficients, 1, coefficients, 1, brightness, contrast, saturation)
			< 0) {
			unusable = true;
			return i420ToRgbScalar(source);
		}

		configured = cache;
	}

	// swscale's x86 conversion works in whole blocks of 8 pixels and drops a block that would not fit
	// the row stride it is given. A plain QImage's rows are exactly width * 4 bytes, so the last
	// width % 8 columns were never written - a strip of uninitialised memory down the right edge - and
	// other widths ran a few pixels past the end of the last row. Padding the rows to whole blocks and
	// adding a spare row is the same fix H264Decoder::decode() carries, for the same reason.
	const int stride = FFALIGN(width, 32) * 4;
	std::uint8_t *const pixels =
		static_cast< std::uint8_t * >(av_malloc(static_cast< std::size_t >(stride) * static_cast< std::size_t >(height + 1)));

	if (!pixels) {
		return i420ToRgbScalar(source);
	}

	const QImage out(pixels, width, height, stride, QImage::Format_RGB32, freePicture, pixels);

	if (out.isNull()) {
		av_free(pixels);
		return i420ToRgbScalar(source);
	}

	const std::uint8_t *sourcePlanes[3] = { source->planes[VPX_PLANE_Y], source->planes[VPX_PLANE_U],
											source->planes[VPX_PLANE_V] };
	const int sourceStrides[3]          = { source->stride[VPX_PLANE_Y], source->stride[VPX_PLANE_U],
											source->stride[VPX_PLANE_V] };
	std::uint8_t *destinationPlanes[1]  = { pixels };
	const int destinationStrides[1]     = { stride };

	sws_scale(cache, sourcePlanes, sourceStrides, 0, height, destinationPlanes, destinationStrides);

	return out;
}
#endif

/// The conversion this build actually uses.
QImage i420ToRgb(const vpx_image_t *source, [[maybe_unused]] void *&swsCache,
				 [[maybe_unused]] void *&swsConfigured, [[maybe_unused]] bool &swsUnusable) {
#ifdef USE_H264
	if (swsUnusable) {
		return i420ToRgbScalar(source);
	}

	SwsContext *cache      = static_cast< SwsContext * >(swsCache);
	SwsContext *configured = static_cast< SwsContext * >(swsConfigured);
	const QImage out       = i420ToRgbSwscale(source, cache, configured, swsUnusable);

	swsCache      = cache;
	swsConfigured = configured;

	return out;
#else
	return i420ToRgbScalar(source);
#endif
}

} // namespace

void VpxDecoder::releaseConverter() {
#ifdef USE_H264
	if (m_sws) {
		sws_freeContext(static_cast< SwsContext * >(m_sws));
		m_sws = nullptr;
	}
#endif

	m_swsConfigured = nullptr;
}

VpxEncoder::VpxEncoder(VpxContent content) : m_content(content) {
}

VpxEncoder::~VpxEncoder() {
	destroy();
}

VpxCodec VpxEncoder::codec() const {
	return m_content == VpxContent::Screen ? VpxCodec::VP9 : VpxCodec::VP8;
}

void VpxEncoder::destroy() {
	if (m_context) {
		vpx_codec_destroy(m_context);
		delete m_context;
		m_context = nullptr;
	}

	if (m_raw) {
		vpx_img_free(m_raw);
		m_raw = nullptr;
	}

	delete static_cast< vpx_codec_enc_cfg_t * >(m_encCfg);
	m_encCfg = nullptr;

	m_width  = 0;
	m_height = 0;
}

void VpxEncoder::setContent(VpxContent content) {
	if (content != m_content) {
		m_content = content;
		destroy();
	}
}

void VpxEncoder::setBitrate(unsigned int kbps) {
	m_bitrate = std::clamp(kbps, 50u, 20000u);

	// Rate control is set at configuration time, so a change takes effect on the next reconfigure.
	destroy();
}

void VpxEncoder::setKeyframeInterval(unsigned int frames) {
	m_keyframeInterval = std::max(1u, frames);
	destroy();
}

void VpxEncoder::setFramerate(unsigned int fps) {
	m_framerate = std::clamp(fps, 1u, 120u);
	destroy();
}

void VpxEncoder::reset() {
	m_forceKeyframe = true;
}

bool VpxEncoder::configure(int width, int height) {
	destroy();

	width  = roundDownToEven(width);
	height = roundDownToEven(height);

	if (width <= 0 || height <= 0) {
		return false;
	}

	const bool screen             = m_content == VpxContent::Screen;
	vpx_codec_iface_t *const face = encoderInterface(codec());

	vpx_codec_enc_cfg_t cfg;

	if (vpx_codec_enc_config_default(face, &cfg, 0) != VPX_CODEC_OK) {
		return false;
	}

	cfg.g_w = static_cast< unsigned int >(width);
	cfg.g_h = static_cast< unsigned int >(height);

	// One tick per frame. The obvious alternative -- a microsecond timebase driven by capture timestamps
	// -- is what this originally did, and it silently disabled rate control: a caller that passes the same
	// timestamp for every frame, or a duration of one microsecond, tells libvpx the frames are a
	// millionth of a second apart, so the per-frame bit budget becomes effectively infinite and the
	// target bitrate is ignored. Counting in frames cannot go wrong that way.
	cfg.g_timebase.num = 1;
	cfg.g_timebase.den = static_cast< int >(m_framerate);

	cfg.rc_target_bitrate = m_bitrate;

	// Constant bitrate rather than quality-targeted. For a live call, a predictable rate matters more
	// than uniform quality: it is what keeps the stream inside what the sender's uplink can carry, rather
	// than bursting whenever the picture gets busy.
	cfg.rc_end_usage = VPX_CBR;

	// No lag: every frame must be available to send immediately. Any lookahead would trade latency for
	// compression, which is the wrong trade in a conversation.
	cfg.g_lag_in_frames = 0;

	// A lost frame must not poison everything after it any longer than necessary.
	cfg.g_error_resilient = VPX_ERROR_RESILIENT_DEFAULT;

	cfg.kf_mode     = VPX_KF_AUTO;
	cfg.kf_max_dist = screen ? SCREEN_KEYFRAME_INTERVAL : m_keyframeInterval;

	if (screen) {
		cfg.g_threads = codecThreads();

		// The real-time settings libvpx's own examples use for screen sharing: a small rate-control buffer,
		// so the rate does not drift far from the target for long, and room to undershoot on a still
		// screen without the encoder trying to spend the difference later.
		cfg.rc_min_quantizer    = 2;
		cfg.rc_max_quantizer    = 52;
		cfg.rc_undershoot_pct   = 50;
		cfg.rc_overshoot_pct    = 50;
		cfg.rc_buf_initial_sz   = 500;
		cfg.rc_buf_optimal_sz   = 600;
		cfg.rc_buf_sz           = 1000;
		cfg.rc_dropframe_thresh = 0;
	} else {
		cfg.g_threads = 1;
	}

	auto *context = new vpx_codec_ctx_t();

	if (vpx_codec_enc_init(context, face, &cfg, 0) != VPX_CODEC_OK) {
		delete context;

		return false;
	}

	m_context = context;

	// Trades compression for speed. Realtime encoding on a call is worth more than a few percent of
	// bitrate, and this keeps the encoder off the critical path.
	vpx_codec_control(m_context, VP8E_SET_CPUUSED, 8);

	if (screen) {
		// VP9's screen-content tools: palette-like coding for flat UI areas, and motion search suited to
		// scrolling rather than camera motion.
		vpx_codec_control(m_context, VP9E_SET_TUNE_CONTENT, VP9E_CONTENT_SCREEN);
		// Rows and tile columns encoded in parallel; without this extra threads barely help.
		vpx_codec_control(m_context, VP9E_SET_ROW_MT, 1);
		vpx_codec_control(m_context, VP9E_SET_TILE_COLUMNS, width >= 1280 ? 2 : 1);
		// Cyclic refresh: quality on a still screen keeps improving a band at a time, instead of the
		// encoder sitting on a soft picture until the next keyframe.
		vpx_codec_control(m_context, VP9E_SET_AQ_MODE, 3);
		// Bounds how much larger a keyframe may be than the per-frame budget.
		vpx_codec_control(m_context, VP8E_SET_MAX_INTRA_BITRATE_PCT, 300);
	} else {
		// Bounds how much larger a keyframe may be than the per-frame budget. Without this a keyframe can
		// be many times the average frame and overflow the transport's maximum unit, which would drop it --
		// and a dropped keyframe means the picture never starts.
		vpx_codec_control(m_context, VP8E_SET_MAX_INTRA_BITRATE_PCT, 400);
	}

	m_raw = vpx_img_alloc(nullptr, VPX_IMG_FMT_I420, static_cast< unsigned int >(width),
						  static_cast< unsigned int >(height), 1);

	if (!m_raw) {
		destroy();

		return false;
	}

	// Keep a copy of the config this encoder was initialised with, so setTargetBitrate() can re-apply it
	// with one field changed. Everything vpx_codec_control() set above is encoder state, not part of cfg, so
	// cfg as passed to enc_init is exactly what a later enc_config_set must carry.
	delete static_cast< vpx_codec_enc_cfg_t * >(m_encCfg);
	m_encCfg = new vpx_codec_enc_cfg_t(cfg);

	m_width         = width;
	m_height        = height;
	m_forceKeyframe = true;
	m_pts           = 0;

	return true;
}

void VpxEncoder::setTargetBitrate(unsigned int kbps) {
	m_bitrate = std::clamp(kbps, 50u, 20000u);

	if (!m_context || !m_encCfg) {
		// Not running yet; the next configure() will use m_bitrate.
		return;
	}

	auto *cfg             = static_cast< vpx_codec_enc_cfg_t * >(m_encCfg);
	cfg->rc_target_bitrate = m_bitrate;

	// Applied live: no re-init, no forced keyframe, rate-control clock undisturbed.
	if (vpx_codec_enc_config_set(m_context, cfg) != VPX_CODEC_OK) {
		// libvpx refused the live update; fall back to the destructive reconfigure (a keyframe on the next
		// frame), which is still correct, just costlier. Rare in practice.
		destroy();
	}
}

std::vector< EncodedVideoUnit > VpxEncoder::encode(const QImage &frame, std::uint32_t streamID,
												   std::uint64_t frameNumber, std::uint64_t captureTimestampUsec,
												   bool forceKeyframe) {
	std::vector< EncodedVideoUnit > units;

	if (frame.isNull()) {
		return units;
	}

	const int width  = roundDownToEven(frame.width());
	const int height = roundDownToEven(frame.height());

	// Neither codec can change resolution within a stream, so a resize means a fresh encoder and a keyframe.
	if (width != m_width || height != m_height) {
		if (!configure(width, height)) {
			return units;
		}
	}

	if (!m_context || !m_raw) {
		return units;
	}

	// ARGB32 is accepted as well as RGB32, because the two are the same 32-bit layout and rgbToI420()
	// reads only qRed/qGreen/qBlue - the byte they disagree about is the one it never touches. Every
	// Windows and PipeWire capture backend allocates ARGB32, so without this every screen frame paid an
	// 8 MB allocation plus an 8 MB read and write to produce a byte-identical picture. H264Encoder
	// already accepts both, for the same reason.
	const QImage source = frame.format() == QImage::Format_RGB32 || frame.format() == QImage::Format_ARGB32
							  ? frame
							  : frame.convertToFormat(QImage::Format_RGB32);

	rgbToI420(source, m_raw);

	const bool wantKeyframe = forceKeyframe || m_forceKeyframe;

	// One frame's worth of the timebase, so rate control has a well-defined budget per frame.
	if (vpx_codec_encode(m_context, m_raw, static_cast< vpx_codec_pts_t >(m_pts), 1,
						 wantKeyframe ? VPX_EFLAG_FORCE_KF : 0, VPX_DL_REALTIME)
		!= VPX_CODEC_OK) {
		return units;
	}

	m_pts++;

	m_forceKeyframe = false;

	vpx_codec_iter_t iter         = nullptr;
	const vpx_codec_cx_pkt_t *pkt = nullptr;

	while ((pkt = vpx_codec_get_cx_data(m_context, &iter)) != nullptr) {
		if (pkt->kind != VPX_CODEC_CX_FRAME_PKT) {
			continue;
		}

		const auto *begin      = static_cast< const Mumble::Protocol::byte * >(pkt->data.frame.buf);
		const std::size_t size = pkt->data.frame.sz;

		const bool isKeyframe = (pkt->data.frame.flags & VPX_FRAME_IS_KEY) != 0;

		m_stats.lastFrameBytes       = size;
		m_stats.lastFrameWasKeyframe = isKeyframe;

		if (size > Mumble::Protocol::VideoFragmenter::maxUnitSize()) {
			// Sending part of a frame nobody can reassemble is worse than sending nothing, and it would
			// consume the receiver's reassembly budget on the way. Counted so this is visible rather
			// than mysterious. Every later frame would reference this one, so start over from a keyframe.
			m_stats.droppedOversize++;
			m_forceKeyframe = true;

			continue;
		}

		EncodedVideoUnit unit;
		unit.header.streamID             = streamID;
		unit.header.frameNumber          = frameNumber;
		unit.header.unitID               = 0;
		unit.header.captureTimestampUsec = captureTimestampUsec;
		unit.header.isKeyframe           = isKeyframe;
		unit.header.isFrameEnd           = true;
		unit.header.x                    = 0;
		unit.header.y                    = 0;
		unit.header.width                = static_cast< std::uint32_t >(m_width);
		unit.header.height               = static_cast< std::uint32_t >(m_height);
		unit.payload.assign(begin, begin + size);

		m_stats.framesEncoded++;
		m_stats.bytesEncoded += size;

		if (isKeyframe) {
			m_stats.keyframes++;
		}

		units.push_back(std::move(unit));
	}

	return units;
}

VpxDecoder::VpxDecoder(VpxCodec codec) : m_codec(codec) {
	open();
}

VpxDecoder::~VpxDecoder() {
	close();
	releaseConverter();
}

void VpxDecoder::open() {
	auto *context = new vpx_codec_ctx_t();

	vpx_codec_dec_cfg_t cfg = {};
	cfg.threads             = codecThreads();

	if (vpx_codec_dec_init(context, decoderInterface(m_codec), &cfg, 0) != VPX_CODEC_OK) {
		delete context;

		return;
	}

	// VP9 decodes into a VpxFrameBufferPool. VP8 cannot take outside buffers and has no need to: only a
	// keyframe sets its size, a packet is one frame, and the peek in decode() reads every one.
	if (m_codec == VpxCodec::VP9) {
		auto pool = std::make_unique< VpxFrameBufferPool >();

		if (vpx_codec_set_frame_buffer_functions(context, &VpxFrameBufferPool::get, &VpxFrameBufferPool::release,
												 pool.get())
			!= VPX_CODEC_OK) {
			vpx_codec_destroy(context);
			delete context;

			return;
		}

		m_frameBuffers = std::move(pool);
	}

	m_context = context;
}

void VpxDecoder::close() {
	if (m_context) {
		vpx_codec_destroy(m_context);
		delete m_context;
		m_context = nullptr;
	}

	// After the context, which hands its buffers back as it is destroyed.
	m_frameBuffers.reset();
}

QImage VpxDecoder::decode(const std::vector< Mumble::Protocol::byte > &payload) {
	QImage image;
	return decode(payload, &image) ? image : QImage();
}

bool VpxDecoder::decode(const std::vector< Mumble::Protocol::byte > &payload, QImage *image) {
	if (!m_context || payload.empty()) {
		return false;
	}

	// The size a frame declares is network input, and libvpx allocates its frame buffers for it while
	// decoding - so the check on the decoded image below comes after the memory has been taken. Where
	// the header says what the size is, it is read first and an oversized frame is never decoded.
	// That is every frame that can set a size in VP8, and the first frame of a VP9 packet when it is a
	// key or intra-only frame. For the rest the peek reports no size, and what is left is
	// VpxFrameBufferPool and the checks after decoding.
	vpx_codec_stream_info_t info = {};

	if (vpx_codec_peek_stream_info(decoderInterface(m_codec), payload.data(),
								   static_cast< unsigned int >(payload.size()), &info)
			== VPX_CODEC_OK
		&& info.w != 0 && info.h != 0 && (info.w > MAX_DECODED_FRAME_WIDTH || info.h > MAX_DECODED_FRAME_HEIGHT)) {
		return false;
	}

	const bool decoded =
		vpx_codec_decode(m_context, payload.data(), static_cast< unsigned int >(payload.size()), nullptr, 0)
		== VPX_CODEC_OK;

	// libvpx sets itself up for each frame's size as it reads the header and keeps that for the frames
	// after, whether or not this one then decodes or shows a picture: a hidden frame shows none, and one
	// packet can carry several frames. VpxFrameBufferPool caps the frame buffers, but not the rest of what
	// libvpx sizes per frame, so the size it now holds is asked after every call, and a context that has
	// taken on a size this client would never show is thrown away. What follows fails until a keyframe.
	if (m_codec == VpxCodec::VP9) {
		int held[2] = { 0, 0 };

		if (vpx_codec_control(m_context, VP9D_GET_FRAME_SIZE, held) == VPX_CODEC_OK
			&& (static_cast< unsigned int >(held[0]) > MAX_DECODED_FRAME_WIDTH
				|| static_cast< unsigned int >(held[1]) > MAX_DECODED_FRAME_HEIGHT)) {
			close();
			open();

			return false;
		}
	}

	if (!decoded) {
		return false;
	}

	vpx_codec_iter_t iter  = nullptr;
	const vpx_image_t *img = vpx_codec_get_frame(m_context, &iter);

	if (!img) {
		return false;
	}

	// The bitstream declares these, so they are network input: see MAX_DECODED_FRAME_WIDTH. Refused
	// before the colour conversion, which is what would do the allocating.
	if (img->d_w == 0 || img->d_h == 0 || img->d_w > MAX_DECODED_FRAME_WIDTH
		|| img->d_h > MAX_DECODED_FRAME_HEIGHT) {
		// A size the peek above did not see. A VP9 context that took one is already gone (see above); a
		// VP8 one would keep its buffers for as long as the stream lasts, so it goes with the frame too.
		// What follows fails to decode until a keyframe, which is what a run of failures asks for.
		if (img->d_w > MAX_DECODED_FRAME_WIDTH || img->d_h > MAX_DECODED_FRAME_HEIGHT) {
			close();
			open();
		}

		return false;
	}

	// Decoding an inter-frame whose reference is missing does not fail - libvpx returns a plausible
	// corrupted image. The frame-continuity tracking upstream is the real defence; this catches what
	// it cannot: a keyframe that itself arrived damaged, or any bookkeeping slip. Costs one control
	// call per frame. The control exists only for VP8; for VP9 the continuity tracking is the defence.
	int corrupted = 0;

	if (m_codec == VpxCodec::VP8 && vpx_codec_control(m_context, VP8D_GET_FRAME_CORRUPTED, &corrupted) == VPX_CODEC_OK
		&& corrupted) {
		return false;
	}

	if (image) {
		*image = i420ToRgb(img, m_sws, m_swsConfigured, m_swsUnusable);

		// A conversion that could not allocate returns a null image. Reporting success with nothing in
		// it would have the caller treat an empty frame as a decoded one, which is how a share goes
		// black without anything saying why; H264Decoder::decode already answers false in this case.
		if (image->isNull()) {
			return false;
		}
	}

	return true;
}
