// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#ifndef MUMBLE_MUMBLE_PIPEWIRESCREENVIDEOSOURCE_H_
#define MUMBLE_MUMBLE_PIPEWIRESCREENVIDEOSOURCE_H_

#include "PortalScreenCast.h"
#include "Timer.h"
#include "VideoSource.h"

#include <QtCore/QMutex>
#include <QtCore/QSize>
#include <QtCore/QTimer>
#include <QtGui/QImage>

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>

// Deliberately no PipeWire headers here. Every file that includes this one would otherwise pull them
// in - MainWindow.cpp among them - and PipeWire's headers do not survive being compiled inside this
// project's unity blobs: SPA macros they depend on go missing even though the same includes compile
// cleanly on their own. Forward declarations are enough for the members below, and the callbacks that
// genuinely need PipeWire types live entirely in the .cpp.
struct pw_thread_loop;
struct pw_context;
struct pw_core;
struct pw_stream;
struct spa_hook;
struct spa_buffer;

/**
 * Captures the screen on Linux: permission from the XDG desktop portal, frames from PipeWire.
 *
 * This is the counterpart of DxgiDisplayVideoSource and WgcWindowVideoSource. It covers both of their
 * jobs, because the choice between a display and a window is made in the portal's own picker rather
 * than in ours - the application is told which PipeWire node to read, and nothing about what the node
 * is showing changes how it is read.
 *
 * Works on Wayland, where nothing else can: the compositor will not let a client read the screen, and
 * the portal exists precisely to mediate that. It is also the preferred path on X11, because the
 * portal's picker is the desktop's own consent step - so this is tried first wherever it answers.
 *
 * X11ScreenVideoSource is the fallback when it does not answer at all, which on XFCE, MATE, Cinnamon
 * and most tiling window managers is the normal case rather than an edge one: their only portal backend
 * is xdg-desktop-portal-gtk, which does not implement ScreenCast. On that path LinuxSharePickerDialog
 * asks which screen to share, rather than everything being grabbed silently.
 *
 * PipeWire runs its own thread. Buffers arrive on it, are converted to QImage there, and are handed
 * over under a mutex; frameReady is emitted on the owning thread by a coalesced queued invocation, so nothing
 * downstream of VideoSource ever runs on a PipeWire callback.
 */
class PipeWireScreenVideoSource : public VideoSource {
	Q_OBJECT

public:
	/// Whether this platform can capture the screen at all - true when a desktop portal is answering.
	static bool isAvailable();

	/**
	 * @param sourceType What to ask the portal to offer. The user still chooses within that.
	 * @param captureCursor Whether the pointer is drawn into the frames.
	 */
	explicit PipeWireScreenVideoSource(PortalScreenCast::SourceType sourceType, bool captureCursor,
									   QObject *parent = nullptr);
	~PipeWireScreenVideoSource() override;

	bool start() override;
	void stop() override;
	bool isRunning() const override { return m_running; }
	QString describe() const override;

	/// Largest frame accepted, per side. A capture source is fed by the compositor rather than by a
	/// peer, but a negotiated format is still external input and an 8K monitor would allocate ~130 MB
	/// per frame at 4 bytes a pixel.
	static constexpr int MAX_DIMENSION = 8192;

	/// PipeWire buffers asked of the compositor - see onStreamParamChanged().
	static constexpr int CAPTURE_BUFFERS     = 3;
	static constexpr int MIN_CAPTURE_BUFFERS = 2;
	static constexpr int MAX_CAPTURE_BUFFERS = 4;

	// Called from the PipeWire thread, by file-static trampolines in the .cpp - public because those
	// are free functions, not members.
	void onStreamParamChanged(std::uint32_t id, const struct spa_pod *param);
	void onStreamProcess();
	/// @param target A pooled image to write the frame into (see pooledFrame()), or null for a new one. It must
	/// be the image's only reference, or writing it would copy it.
	static QImage imageFromBuffer(const spa_buffer *buffer, QSize size, std::uint32_t format,
								  QImage *target = nullptr);
	/// A pool slot no other code still holds, sized for @p size, or null when all are in use.
	QImage *pooledFrame(QSize size);
	void onCoreDone(std::uint32_t id, int sequence);
	void onCoreError(const char *message);
	/// @param state A pw_stream_state, passed as int so this header needs no PipeWire types.
	void onStreamStateChanged(int state, const char *error);

protected:
	/// Hands a converted frame to the Qt side. Called on the PipeWire thread.
	void publishFrame(const QImage &frame, std::uint64_t captureTimestampUsec);

	/// Drains the pending frame on the owning thread and emits frameReady.
	void deliverPendingFrame();

	/// Counts an unreadable buffer and reports through failed() once the run is long enough to mean
	/// the user is looking at nothing. PipeWire thread.
	void reportPersistentDrop(const QString &reason);

	void teardown();
	void queueFailure(const QString &reason);
	void pollHealth();

	std::unique_ptr< PortalScreenCast > m_portal;

	PortalScreenCast::SourceType m_sourceType;
	bool m_captureCursor;

	pw_thread_loop *m_loop = nullptr;
	pw_context *m_context  = nullptr;
	pw_core *m_core        = nullptr;
	pw_stream *m_stream    = nullptr;
	/// Listener storage for m_stream. pw_stream_add_listener does not own or free this, so it is kept
	/// for the stream's lifetime and deleted in teardown() - previously it was allocated and leaked on
	/// every start(). A pointer (not a by-value member) so the header needs no spa headers.
	spa_hook *m_streamListener          = nullptr;
	spa_hook *m_coreListener            = nullptr;
	int m_healthSequence                = -1;
	std::uint64_t m_healthStartedAtUsec = 0;
	QTimer m_healthTimer;
	QTimer m_firstFrameTimer;
	std::atomic< std::uint64_t > m_generation{ 0 };

	/// Negotiated format. Written on the PipeWire thread during param negotiation, read there too.
	QSize m_size;
	std::uint32_t m_spaFormat = 0;

	/// Unreadable buffers in a row (PipeWire thread only). A solid second of them is reported through
	/// failed() instead of being dropped in silence - the shipped bug was precisely a healthy-looking
	/// stream whose every frame was quietly unusable.
	int m_consecutiveDrops                                = 0;
	static constexpr int CONSECUTIVE_DROPS_BEFORE_FAILURE = 30;

	/// Whether any frame has ever been handed to the Qt side, for the first-frame watchdog.
	std::atomic< bool > m_everPublished{ false };
	static constexpr int FIRST_FRAME_TIMEOUT_MSEC = 8000;

	std::atomic< bool > m_running{ false };

	/// Most recent frame, waiting to be picked up by the owning thread. Only the newest is kept: this
	/// is live video, and a backlog would show the viewer the past rather than the present.
	QMutex m_frameMutex;
	QImage m_pendingFrame;
	/// Frame images reused across frames, PipeWire thread only - see pooledFrame(). Four: one being written,
	/// and one each that m_pendingFrame, the broadcaster and the encoder can still be holding.
	std::array< QImage, 4 > m_framePool;
	std::uint64_t m_pendingTimestampUsec = 0;
	bool m_hasPendingFrame               = false;
	bool m_deliveryQueued                = false;

	Timer m_clock;

	/// When the last frame was handed to the encoder side, on m_clock; guarded by m_frameMutex. Used to enforce
	/// the share's frame rate setting on this side of the compositor - see deliverPendingFrame().
	std::uint64_t m_lastDeliveredUsec = 0;
	bool m_hasDelivered               = false;

	QString m_description;
};

#endif // MUMBLE_MUMBLE_PIPEWIRESCREENVIDEOSOURCE_H_
