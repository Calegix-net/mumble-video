// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#include "PipeWireScreenVideoSource.h"

#include <QtCore/QMutexLocker>
#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <algorithm>

// CMake adds PipeWire's include directories with SYSTEM, which is what makes these compile at all:
// they are C headers built on GNU statement expressions and implicit conversions that this project's
// -Wpedantic -Wsign-conversion -Werror rejects outright. Worth knowing because the failure is
// unreadable - the macros using those extensions fail to expand and the errors that surface are
// "SPA_ROUND_UP was not declared", pointing inside PipeWire rather than at the warning flags.
#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/utils/result.h>

#include <cstring>

namespace {

/// PipeWire has to be initialised once per process before anything else in the library is called.
void ensurePipeWireInitialised() {
	static const bool initialised = [] {
		pw_init(nullptr, nullptr);
		return true;
	}();
	(void) initialised;
}

/**
 * Converts one row of a captured buffer to ARGB32.
 *
 * The portal negotiates BGRA/RGBA/BGRx/RGBx, and which one arrives depends on the compositor. QImage's
 * Format_ARGB32 is BGRA in memory on little-endian, so BGRA is a straight copy and the rest are
 * per-pixel swaps. Alpha from a screen capture is not meaningful - a compositor may hand back zero in
 * it - so the x-variants are forced opaque and the alpha ones are too.
 */
void convertRow(std::uint32_t spaFormat, const std::uint8_t *src, QRgb *dst, int width) {
	switch (spaFormat) {
		case SPA_VIDEO_FORMAT_BGRA:
		case SPA_VIDEO_FORMAT_BGRx:
			for (int x = 0; x < width; ++x) {
				const std::uint8_t *p = src + 4 * x;
				dst[x]                = qRgb(p[2], p[1], p[0]);
			}
			break;
		case SPA_VIDEO_FORMAT_RGBA:
		case SPA_VIDEO_FORMAT_RGBx:
			for (int x = 0; x < width; ++x) {
				const std::uint8_t *p = src + 4 * x;
				dst[x]                = qRgb(p[0], p[1], p[2]);
			}
			break;
		default:
			// Never negotiated, so unreachable; leaving the row untouched is better than reading it as
			// a format it is not.
			break;
	}
}

} // namespace

namespace {

// File-static rather than class members, so their PipeWire-typed signatures stay out of the header.
void streamStateChangedTrampoline(void *data, pw_stream_state, pw_stream_state state, const char *error) {
	static_cast< PipeWireScreenVideoSource * >(data)->onStreamStateChanged(static_cast< int >(state), error);
}

void streamParamChangedTrampoline(void *data, std::uint32_t id, const spa_pod *param) {
	static_cast< PipeWireScreenVideoSource * >(data)->onStreamParamChanged(id, param);
}

void streamProcessTrampoline(void *data) {
	static_cast< PipeWireScreenVideoSource * >(data)->onStreamProcess();
}

void coreDone(void *data, std::uint32_t id, int seq) {
	static_cast< PipeWireScreenVideoSource * >(data)->onCoreDone(id, seq);
}
void coreError(void *data, std::uint32_t, int, int, const char *message) {
	static_cast< PipeWireScreenVideoSource * >(data)->onCoreError(message);
}

} // namespace

bool PipeWireScreenVideoSource::isAvailable() {
	return PortalScreenCast::isAvailable();
}

PipeWireScreenVideoSource::PipeWireScreenVideoSource(PortalScreenCast::SourceType sourceType, bool captureCursor,
													 QObject *parent)
	: VideoSource(parent), m_sourceType(sourceType), m_captureCursor(captureCursor) {
	ensurePipeWireInitialised();
	m_healthTimer.setInterval(1000);
	connect(&m_healthTimer, &QTimer::timeout, this, &PipeWireScreenVideoSource::pollHealth);
	m_firstFrameTimer.setSingleShot(true);
	m_firstFrameTimer.setInterval(FIRST_FRAME_TIMEOUT_MSEC);
	connect(&m_firstFrameTimer, &QTimer::timeout, this, [this] {
		if (m_running && !m_everPublished)
			queueFailure(tr("The screen share started but no frames arrived from the compositor."));
	});
}

PipeWireScreenVideoSource::~PipeWireScreenVideoSource() {
	stop();
}

QString PipeWireScreenVideoSource::describe() const {
	return m_description.isEmpty() ? tr("Screen") : m_description;
}

bool PipeWireScreenVideoSource::start() {
	if (m_running || m_portal) {
		return true;
	}

	if (!PortalScreenCast::isAvailable()) {
		emit failed(tr("No desktop portal is available, so the screen cannot be shared."));

		return false;
	}

	m_portal = std::make_unique< PortalScreenCast >(this);

	const QPointer< PortalScreenCast > portal(m_portal.get());
	// Queued on purpose: the handler tears the portal down, and PortalScreenCast emits failed() from
	// inside its own methods - destroying the sender mid-emit is the same use-after-free the camera
	// error path once had.
	connect(
		m_portal.get(), &PortalScreenCast::failed, this,
		[this, portal](const QString &reason) {
			if (!portal || m_portal.get() != portal.data())
				return;
			teardown();
			emit failed(reason);
		},
		Qt::QueuedConnection);

	// The PipeWire side cannot be built until the portal has produced a node, and the portal is
	// asynchronous because it is showing the user a dialog. start() therefore returns true meaning
	// "the request is under way", exactly as CameraVideoSource does for an asynchronous camera.
	connect(m_portal.get(), &PortalScreenCast::ready, this, [this]() {
		m_description = m_portal->describe();

		m_loop = pw_thread_loop_new("mumble-screencast", nullptr);

		if (!m_loop) {
			teardown();
			emit failed(tr("Could not start the screen capture thread."));

			return;
		}

		pw_thread_loop_lock(m_loop);

		m_context = pw_context_new(pw_thread_loop_get_loop(m_loop), nullptr, 0);

		// The descriptor is handed to PipeWire, which takes ownership of it (and closes it on both
		// disconnect and failure) - so the portal object must relinquish it first, or its own close()
		// would close the same fd a second time.
		m_core = m_context ? pw_context_connect_fd(m_context, m_portal->takePipeWireFd(), nullptr, 0) : nullptr;

		if (!m_core) {
			pw_thread_loop_unlock(m_loop);
			teardown();
			emit failed(tr("Could not connect to PipeWire for screen capture."));

			return;
		}

		static const pw_core_events coreEvents = [] {
			pw_core_events events{};
			events.version = PW_VERSION_CORE_EVENTS;
			events.done    = &coreDone;
			events.error   = &coreError;
			return events;
		}();
		m_coreListener = new spa_hook{};
		pw_core_add_listener(m_core, m_coreListener, &coreEvents, this);

		// Zero-initialised and then assigned rather than written as a designated initialiser: the
		// struct has members this code does not use, and naming only some of them is a warning here
		// and a hazard whenever PipeWire adds more.
		static pw_stream_events streamEvents = {};
		streamEvents.version                 = PW_VERSION_STREAM_EVENTS;
		streamEvents.state_changed           = &streamStateChangedTrampoline;
		streamEvents.param_changed           = &streamParamChangedTrampoline;
		streamEvents.process                 = &streamProcessTrampoline;

		m_stream = pw_stream_new(m_core, "mumble-screen-capture",
								 pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
												   PW_KEY_MEDIA_ROLE, "Screen", nullptr));

		if (!m_stream) {
			pw_thread_loop_unlock(m_loop);
			teardown();
			emit failed(tr("Could not create the screen capture stream."));

			return;
		}

		if (!m_streamListener) {
			m_streamListener = new spa_hook{};
		} else {
			spa_hook_remove(m_streamListener);
		}

		pw_stream_add_listener(m_stream, m_streamListener, &streamEvents, this);

		std::uint8_t paramBuffer[1024];
		spa_pod_builder builder = SPA_POD_BUILDER_INIT(paramBuffer, sizeof(paramBuffer));

		// Every packed 32-bit RGB layout a compositor is likely to offer. Narrower would risk a
		// compositor having nothing in common with us; wider would mean writing planar conversions
		// for formats screen capture does not produce.
		// Named because the builder macros take addresses, and the SPA_RECTANGLE/SPA_FRACTION macros
		// produce rvalues.
		const spa_rectangle preferredSize = SPA_RECTANGLE(1920, 1080);
		const spa_rectangle minSize       = SPA_RECTANGLE(1, 1);
		const spa_rectangle maxSize       = SPA_RECTANGLE(MAX_DIMENSION, MAX_DIMENSION);
		// The share's frame rate setting, both as the rate asked for and as the ceiling: the compositor
		// otherwise sends up to its refresh rate, which is encoder work for frames the setting says not to
		// send - or, asked for a fixed 30 as before, holds a share set to 60 at 30.
		const std::uint32_t framerate     = m_maxFramerate > 0 ? m_maxFramerate : DEFAULT_FRAMERATE;
		const spa_fraction preferredRate  = SPA_FRACTION(framerate, 1);
		const spa_fraction minRate        = SPA_FRACTION(0, 1);
		const spa_fraction maxRate        = SPA_FRACTION(framerate, 1);

		const spa_pod *params[1];
		params[0] = static_cast< const spa_pod * >(spa_pod_builder_add_object(
			&builder, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
			SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
			SPA_FORMAT_VIDEO_format,
			SPA_POD_CHOICE_ENUM_Id(5, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBA,
								   SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_RGBx),
			SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&preferredSize, &minSize, &maxSize),
			SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&preferredRate, &minRate, &maxRate)));

		const int connected = pw_stream_connect(
			m_stream, PW_DIRECTION_INPUT, m_portal->nodeId(),
			static_cast< pw_stream_flags >(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), params, 1);

		// Written while the loop is still locked, so no process callback can observe them mid-write:
		// the callbacks read both, and the loop starts the moment it is unlocked and started.
		m_clock.restart();
		m_running = true;

		pw_thread_loop_unlock(m_loop);

		if (connected < 0) {
			teardown();
			emit failed(tr("Could not connect to the shared screen."));

			return;
		}

		if (pw_thread_loop_start(m_loop) < 0) {
			teardown();
			emit failed(tr("Could not start the screen capture thread."));

			return;
		}

		// If the stream connects but no frame ever arrives - a compositor stuck in PAUSED, a portal
		// bug - nothing else in this file would ever notice, because every other failure report is
		// driven by a callback that needs the stream to be doing *something*. The watchdog turns
		// "silently nothing" into a message.
		m_firstFrameTimer.start();
		m_healthTimer.start();
	});

	if (!m_portal->requestAccess(m_sourceType, m_captureCursor)) {
		teardown();
		const QString detail = m_portal->lastError();
		emit failed(detail.isEmpty()
					 ? tr("Could not ask the desktop portal for permission to share the screen.")
					 : tr("Could not ask the desktop portal for permission to share the screen: %1").arg(detail));

		return false;
	}

	return true;
}

void PipeWireScreenVideoSource::stop() {
	teardown();
}

void PipeWireScreenVideoSource::teardown() {
	m_running = false;
	m_firstFrameTimer.stop();
	m_healthTimer.stop();

	if (m_loop) {
		// Stopped before anything it might be using is destroyed, so no callback can run against a
		// half-torn-down object.
		pw_thread_loop_stop(m_loop);
	}
	++m_generation;

	if (m_streamListener) {
		spa_hook_remove(m_streamListener);
		delete m_streamListener;
		m_streamListener = nullptr;
	}
	if (m_stream) {
		pw_stream_destroy(m_stream);
		m_stream = nullptr;
	}
	if (m_coreListener) {
		spa_hook_remove(m_coreListener);
		delete m_coreListener;
		m_coreListener = nullptr;
	}

	if (m_core) {
		pw_core_disconnect(m_core);
		m_core = nullptr;
	}

	if (m_context) {
		pw_context_destroy(m_context);
		m_context = nullptr;
	}

	if (m_loop) {
		pw_thread_loop_destroy(m_loop);
		m_loop = nullptr;
	}

	m_portal.reset();
	m_size             = QSize();
	m_spaFormat        = 0;
	m_everPublished    = false;
	m_consecutiveDrops = 0;
	m_healthSequence   = -1;
	m_description.clear();

	QMutexLocker lock(&m_frameMutex);
	m_pendingFrame    = QImage();
	for (QImage &image : m_framePool) {
		image = QImage();
	}
	m_hasPendingFrame = false;
	m_deliveryQueued  = false;
	m_hasDelivered    = false;
}

void PipeWireScreenVideoSource::onStreamStateChanged(int state, const char *error) {
	if (!m_running || (state != PW_STREAM_STATE_ERROR && state != PW_STREAM_STATE_UNCONNECTED))
		return;
	queueFailure(
		tr("Screen sharing stopped: %1").arg(error ? QString::fromUtf8(error) : tr("the capture stream disconnected")));
}

void PipeWireScreenVideoSource::queueFailure(const QString &reason) {
	const auto generation = m_generation.load();
	QMetaObject::invokeMethod(
		this,
		[this, generation, reason] {
			if (generation != m_generation)
				return;
			teardown();
			emit failed(reason);
		},
		Qt::QueuedConnection);
}

void PipeWireScreenVideoSource::pollHealth() {
	if (!m_running || !m_loop)
		return;
	const auto now = static_cast< std::uint64_t >(m_clock.elapsed().count());
	bool timedOut  = false;
	pw_thread_loop_lock(m_loop);
	if (m_healthSequence != -1 && now - m_healthStartedAtUsec >= 5000000)
		timedOut = true;
	if (m_core && m_stream && m_everPublished && m_size.isValid() && !m_consecutiveDrops && m_healthSequence == -1
		&& pw_stream_get_state(m_stream, nullptr) == PW_STREAM_STATE_STREAMING) {
		m_healthSequence      = pw_core_sync(m_core, PW_ID_CORE, 0);
		m_healthStartedAtUsec = now;
		if (m_healthSequence < 0)
			timedOut = true;
	}
	pw_thread_loop_unlock(m_loop);
	if (timedOut)
		queueFailure(tr("PipeWire stopped responding to screen capture requests."));
}

void PipeWireScreenVideoSource::onCoreDone(std::uint32_t id, int sequence) {
	if (id != PW_ID_CORE || sequence != m_healthSequence || m_healthSequence == -1)
		return;
	m_healthSequence = -1;
	if (!m_running || !m_stream || !m_size.isValid() || m_consecutiveDrops
		|| pw_stream_get_state(m_stream, nullptr) != PW_STREAM_STATE_STREAMING)
		return;
	const auto generation = m_generation.load();
	const auto timestamp  = static_cast< std::uint64_t >(m_clock.elapsed().count());
	QMetaObject::invokeMethod(
		this,
		[this, generation, timestamp] {
			if (m_running && generation == m_generation)
				emit captureIdle(timestamp);
		},
		Qt::QueuedConnection);
}

void PipeWireScreenVideoSource::onCoreError(const char *message) {
	if (m_running)
		queueFailure(
			tr("Screen sharing stopped: %1").arg(message ? QString::fromUtf8(message) : tr("PipeWire disconnected")));
}

void PipeWireScreenVideoSource::onStreamParamChanged(std::uint32_t id, const spa_pod *param) {
	if (id != SPA_PARAM_Format) {
		return;
	}

	m_size      = QSize();
	m_spaFormat = 0;
	// A null param is PipeWire clearing the format for renegotiation. Stale geometry must not survive
	// it: frames after a renegotiation to another size or layout would be converted with the old one.
	if (!param) {
		m_size      = QSize();
		m_spaFormat = 0;

		return;
	}

	std::uint32_t mediaType    = 0;
	std::uint32_t mediaSubtype = 0;

	if (spa_format_parse(param, &mediaType, &mediaSubtype) < 0 || mediaType != SPA_MEDIA_TYPE_video
		|| mediaSubtype != SPA_MEDIA_SUBTYPE_raw) {
		queueFailure(tr("The compositor selected an unsupported screen capture format."));
		return;
	}

	spa_video_info_raw info{};

	if (spa_format_video_raw_parse(param, &info) < 0) {
		queueFailure(tr("Could not read the screen capture format."));
		return;
	}

	const int width  = static_cast< int >(info.size.width);
	const int height = static_cast< int >(info.size.height);

	// The negotiated size comes from outside this process. A compositor will not offer something
	// absurd, but nothing here should depend on that - and rejecting it silently would leave the
	// stream "running" with every frame dropped, so the user is told.
	if (width <= 0 || height <= 0 || width > MAX_DIMENSION || height > MAX_DIMENSION) {
		queueFailure(tr("The shared screen is too large to capture."));

		return;
	}

	if (info.format != SPA_VIDEO_FORMAT_BGRA && info.format != SPA_VIDEO_FORMAT_BGRx
		&& info.format != SPA_VIDEO_FORMAT_RGBA && info.format != SPA_VIDEO_FORMAT_RGBx) {
		queueFailure(tr("The compositor selected an unsupported screen capture format."));
		return;
	}
	m_size      = QSize(width, height);
	m_spaFormat = info.format;

	// Answer the negotiation by restricting buffer types to memory this process can actually map.
	// Without this the compositor is free to hand over DMA-BUF (GPU) buffers - Mutter and KWin both
	// prefer them - and PW_STREAM_FLAG_MAP_BUFFERS deliberately does not map those, so every frame
	// arrives with a null data pointer and is dropped while the stream looks perfectly healthy.
	// That was the shipped bug: portal accepted, no error anywhere, and the video panel never
	// appeared because not one frame ever made it through. This is the same answer OBS and
	// Chromium's capturer give.
	std::uint8_t buffer[512];
	spa_pod_builder builder = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));

	const spa_pod *params[1];
	//
	// The buffer count is asked for too. Left open, Mutter allocates eight, and at 3440x1440 BGRx each one
	// is 19.8 MB of shared memory mapped into this process: 158 MB for a share. A frame is copied out and
	// its buffer handed straight back (onStreamProcess()), so this side never holds more than one; three
	// leaves the compositor one to fill while another waits.
	params[0] = static_cast< const spa_pod * >(spa_pod_builder_add_object(
		&builder, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
		SPA_POD_CHOICE_RANGE_Int(CAPTURE_BUFFERS, MIN_CAPTURE_BUFFERS, MAX_CAPTURE_BUFFERS),
		SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int((1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr))));

	if (m_stream && pw_stream_update_params(m_stream, params, 1) < 0)
		queueFailure(tr("Could not negotiate readable screen capture buffers."));
}

void PipeWireScreenVideoSource::onStreamProcess() {
	if (!m_stream || !m_size.isValid() || m_spaFormat == 0) {
		return;
	}

	pw_buffer *buffer = pw_stream_dequeue_buffer(m_stream);

	if (!buffer) {
		return;
	}

	const bool emptyChunk = buffer->buffer && buffer->buffer->n_datas && buffer->buffer->datas
							&& buffer->buffer->datas[0].chunk
							&& (static_cast< std::uint32_t >(buffer->buffer->datas[0].chunk->flags) & SPA_CHUNK_FLAG_EMPTY);

	QImage frame = imageFromBuffer(buffer->buffer, m_size, m_spaFormat, pooledFrame(m_size));
	pw_stream_queue_buffer(m_stream, buffer);

	if (emptyChunk) {
		// Not a drop, not a frame: the compositor had nothing new to show. The last frame delivered stays
		// the current picture. Not counted towards the persistent-drop failure either.
		return;
	}

	if (frame.isNull()) {
		reportPersistentDrop(tr("The compositor is delivering screen frames in a form this client cannot read."));
		return;
	}
	m_consecutiveDrops = 0;
	publishFrame(frame, static_cast< std::uint64_t >(m_clock.elapsed().count()));
}

QImage *PipeWireScreenVideoSource::pooledFrame(QSize size) {
	// A screen share allocated a new full-size image for every frame - 19.8 MB at 3440x1440, up to sixty
	// times a second - and freed each one on another thread once the encoder was done with it. glibc keeps
	// memory freed like that for reuse rather than returning it, so the process grew by hundreds of
	// megabytes over a long share. The pool hands back an image nobody else holds any more (its last
	// reference is this one) and only allocates when every pooled image is still in use downstream.
	//
	// The slot itself is returned, not a copy of it: imageFromBuffer() writes into it while this is its only
	// reference, so writing does not detach (copy) it, and only then is it shared with the frame it becomes.
	for (QImage &image : m_framePool) {
		if (!image.isNull() && image.size() == size && image.isDetached()) {
			return &image;
		}
	}
	for (QImage &image : m_framePool) {
		if (image.isNull() || image.size() != size || image.isDetached()) {
			image = QImage(size, QImage::Format_RGB32);
			return &image;
		}
	}
	// Every slot is still referenced downstream: imageFromBuffer() makes a one-off image, freed as usual.
	return nullptr;
}

QImage PipeWireScreenVideoSource::imageFromBuffer(const spa_buffer *buffer, QSize size, std::uint32_t format,
												  QImage *target) {
	if (!buffer || !buffer->n_datas || !buffer->datas || !size.isValid() || size.width() <= 0 || size.height() <= 0
		|| size.width() > MAX_DIMENSION || size.height() > MAX_DIMENSION)
		return {};
	if (format != SPA_VIDEO_FORMAT_BGRA && format != SPA_VIDEO_FORMAT_BGRx && format != SPA_VIDEO_FORMAT_RGBA
		&& format != SPA_VIDEO_FORMAT_RGBx)
		return {};
	const spa_data &data = buffer->datas[0];
	if (!data.data || !data.maxsize || !data.chunk
		|| (static_cast< std::uint32_t >(data.chunk->flags) & SPA_CHUNK_FLAG_CORRUPTED))
		return {};
	const auto rowBytes = static_cast< std::uint64_t >(size.width()) * 4;
	const auto stride   = data.chunk->stride;
	if (stride < 0 || static_cast< std::uint64_t >(stride) < rowBytes)
		return {};
	// Chunk offsets wrap at maxsize. Use wide arithmetic and validate the actual last
	// pixel, not padding after the final row, before touching producer-owned memory.
	const auto offset    = data.chunk->offset % data.maxsize;
	const auto available = std::min(data.chunk->size, data.maxsize);
	const auto needed =
		static_cast< std::uint64_t >(stride) * static_cast< std::uint64_t >(size.height() - 1) + rowBytes;
	if (needed > available || needed > data.maxsize - offset)
		return {};
	// RGB32, not ARGB32: convertRow() writes opaque pixels (qRgb), and RGB32 is what the VP8/VP9 and tile
	// encoders take as is - anything else they convert first, which is another full-size copy per frame.
	const bool inPlace = target && target->size() == size && target->format() == QImage::Format_RGB32;
	QImage ownFrame;
	if (!inPlace) {
		ownFrame = QImage(size, QImage::Format_RGB32);
	}
	QImage &frame = inPlace ? *target : ownFrame;
	if (frame.isNull())
		return {};
	if (static_cast< std::uint32_t >(data.chunk->flags) & SPA_CHUNK_FLAG_EMPTY) {
		// A buffer with no picture in it. This used to be turned into a genuinely black frame, which was
		// worse than useless: every viewer saw the share flash to black, the encoder recorded every tile
		// as "black", and the next real frame was a forced all-tiles burst - exactly the burst that loses
		// tiles and leaves black rectangles behind. The previous frame stays valid; this one is skipped.
		return {};
	}
	const auto *base = static_cast< const std::uint8_t * >(data.data) + offset;
	for (int y = 0; y < size.height(); ++y)
		convertRow(format, base + static_cast< std::size_t >(y) * static_cast< std::size_t >(stride),
				   reinterpret_cast< QRgb * >(frame.scanLine(y)), size.width());
	return frame;
}

void PipeWireScreenVideoSource::reportPersistentDrop(const QString &reason) {
	// Transient drops are normal (negotiation, an occasional bad chunk); a solid second of them means
	// the user is staring at nothing and deserves to know why. Reported once - the failed() handlers
	// tear this source down, so a second report would race destruction.
	if (++m_consecutiveDrops != CONSECUTIVE_DROPS_BEFORE_FAILURE) {
		return;
	}

	queueFailure(reason);
}

void PipeWireScreenVideoSource::publishFrame(const QImage &frame, std::uint64_t captureTimestampUsec) {
	if (!m_running || frame.isNull())
		return;
	m_everPublished       = true;
	bool scheduleDelivery = false;
	{
		QMutexLocker lock(&m_frameMutex);

		// Replaced rather than queued: only the newest frame is worth having, and a queue would build
		// latency whenever the encoder is slower than the compositor.
		m_pendingFrame         = frame;
		m_pendingTimestampUsec = captureTimestampUsec;
		m_hasPendingFrame      = true;
		scheduleDelivery       = !m_deliveryQueued;
		m_deliveryQueued       = true;
	}

	// Hops to the owning thread, so frameReady - and everything the broadcaster does in response - runs
	// where the rest of the client does, not on a PipeWire callback.
	if (scheduleDelivery) {
		const auto generation = m_generation.load();
		QMetaObject::invokeMethod(
			this,
			[this, generation]() {
				if (generation == m_generation)
					deliverPendingFrame();
			},
			Qt::QueuedConnection);
	}
}

void PipeWireScreenVideoSource::deliverPendingFrame() {
	QImage frame;
	std::uint64_t timestamp = 0;
	std::uint64_t waitUsec  = 0;

	{
		QMutexLocker lock(&m_frameMutex);

		if (!m_hasPendingFrame) {
			m_deliveryQueued = false;
			return;
		}

		// The frame rate setting is only a request in the format negotiation, and a compositor is free to
		// ignore it and deliver at its refresh rate. Logs from a real share showed 68 fps and ~22 Mbit/s going
		// out against a 30 fps / 10 Mbit/s setting; a viewer on a slower link could not keep up, lost frames
		// and froze until the next keyframe. So the cap is enforced here too. Frames are coalesced, not
		// dropped: the newest stays pending and goes out when the interval is up, because a compositor that
		// only sends on change will not send the last change again - dropping it would leave viewers on a
		// stale picture until something else changed. 90% of the interval, so ordinary timing jitter at a
		// 60 Hz source and a 30 fps cap does not push every other frame to the following interval.
		const unsigned int cap     = m_maxFramerate > 0 ? m_maxFramerate : DEFAULT_FRAMERATE;
		const std::uint64_t minGap = (1000000ull / cap) * 9 / 10;
		const auto nowUsec         = static_cast< std::uint64_t >(m_clock.elapsed().count());
		if (m_hasDelivered && nowUsec >= m_lastDeliveredUsec && nowUsec - m_lastDeliveredUsec < minGap) {
			// Too soon. m_deliveryQueued stays set: the timer below is the one outstanding delivery, and
			// frames published meanwhile just replace the pending one.
			waitUsec = minGap - (nowUsec - m_lastDeliveredUsec);
		} else {
			m_deliveryQueued    = false;
			frame               = m_pendingFrame;
			timestamp           = m_pendingTimestampUsec;
			m_hasPendingFrame   = false;
			m_lastDeliveredUsec = nowUsec;
			m_hasDelivered      = true;
		}
	}

	if (waitUsec > 0) {
		const auto generation = m_generation.load();
		QTimer::singleShot(static_cast< int >((waitUsec + 999) / 1000), this, [this, generation]() {
			if (generation == m_generation)
				deliverPendingFrame();
		});
		return;
	}

	if (!frame.isNull()) {
		emit frameReady(frame, timestamp);
	}
}
