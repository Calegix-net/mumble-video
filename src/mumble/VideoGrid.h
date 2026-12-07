// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#ifndef MUMBLE_MUMBLE_VIDEOGRID_H_
#define MUMBLE_MUMBLE_VIDEOGRID_H_

#include "PlayoutDelay.h"
#include "VideoFrameDump.h"
#include "VpxCodec.h"
#ifdef USE_H264
#	include "H264Codec.h"
#endif

#include <QtCore/QByteArray>
#include <QtCore/QDeadlineTimer>
#include <QtCore/QList>
#include <QtCore/QPoint>
#include <QtCore/QRect>
#include <QtCore/QString>
#include <QtGui/QImage>
#include <QtGui/QRegion>
#include <QtWidgets/QWidget>

#include <atomic>
#include <cstdint>
#include <functional>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <unordered_map>
#include <vector>

class QEnterEvent;
class QGraphicsItem;
class QKeyEvent;
class QLabel;
class QMouseEvent;
class QResizeEvent;
class QSlider;
class QThread;
class QTimer;
class QToolButton;

/**
 * Displays the video other participants are sharing.
 *
 * Each sender gets one surface that tiles are painted into as they arrive. That is the whole reason the
 * TiledImage codec works: a tile is a complete JPEG covering a known rectangle, so a surface can be
 * updated in pieces and remains coherent even when some tiles are lost, rather than needing a whole
 * frame before anything can be shown.
 *
 * Surfaces are grown to fit the tiles that arrive rather than sized from an announced resolution. The
 * announcement travels over TCP and the tiles over UDP, so the two can arrive in either order, and a
 * surface that has to wait for the announcement would show nothing until it turned up.
 *
 * Everything reaching this class has been relayed by the server and therefore originates with another
 * client, so the geometry on a tile is treated as untrusted: surfaces are bounded, tiles that would land
 * outside one are refused, and the number of senders on screen is capped.
 *
 * Which decoder a unit is fed to comes from the stream's announcement, never from the bytes themselves.
 * The payload is attacker-controlled, so letting it select the decoder would turn every format the
 * client can parse into attack surface. A stream whose codec was never announced, or was announced as
 * one this build does not know, is dropped rather than guessed at.
 *
 * Your own camera and your own screen share each get a permanently reserved cell of their own - see
 * m_selfCameraFrame/m_selfScreenFrame - so that another participant's stream starting, stopping or being
 * re-announced can never so much as move your own tile, let alone hide it. Every other tile carries a
 * small hover-reveal control strip: a fullscreen toggle on every tile, and, on a remote sender's tile, an
 * eyeball watch/unwatch toggle and - for a screen share specifically, which is the only kind of stream
 * with audio of its own - a volume slider.
 *
 * A remote stream starts out unwatched: announced, it claims its cell and shows a greyed-out preview
 * placeholder immediately, but nothing is actually decoded - and nothing is even asked of the server -
 * until its eyeball is clicked (or its placeholder double-clicked, the same thing by the more discoverable
 * route every other tile's double-click already means). This is what keeps many people sharing at once
 * affordable: the cost of decoding a stream is only ever paid for the ones somebody actually chose to
 * watch. Watching a stream and then choosing to stop unsubscribes from it over the network (the sender
 * keeps broadcasting to everyone else) and returns its cell to the same placeholder, rather than removing
 * the tile and its cell outright, which would just be this class's own reshuffling bug by another name.
 */
class VideoGrid : public QWidget {
	Q_OBJECT

public:
	/// Someone watching one of your own streams, as their client reported it - see setOwnViewers().
	struct Viewer {
		QString name;
		/// The volume they hear your screen share at, in percent; -1 when there is none (a camera).
		int volumePercent = -1;
	};

	/// Widest and tallest a surface may become. A tile claiming to belong at a huge offset must not be
	/// able to make the client allocate a correspondingly huge image.
	static constexpr int MAX_SURFACE_WIDTH  = 3840;
	static constexpr int MAX_SURFACE_HEIGHT = 2160;

	/// A tiled picture's canvas is enlarged to exactly what a tile needs at most this many times, and after that
	/// by at least CANVAS_GROWTH_STEP pixels at a time. Each enlargement copies the whole canvas, so a sender
	/// placing every tile a pixel further out than the last had the viewer copy a screen-sized picture thousands
	/// of times over, frozen meanwhile. A sender of this software announces its picture's size, and the canvas
	/// starts at that (see Surface::announcedSize).
	static constexpr int MAX_EXACT_CANVAS_GROWTHS = 16;
	static constexpr int CANVAS_GROWTH_STEP       = 256;

	/// Upper bound on how many distinct tile positions one surface's watermark map (tileFrameNumbers)
	/// may track. A conforming TiledImage sender repaints a tile-grid-aligned set of positions; at the
	/// smallest tile size it will use (16px, see VideoEncoder) a full 3840x2160 surface is 240x135 =
	/// 32,400 of them, so this sits comfortably above any legitimate working set. A malicious sender can
	/// instead place tiles at arbitrary sub-tile offsets - up to millions of distinct positions - which
	/// without a bound would grow the map without limit; past this the map is pruned, and reset if that
	/// does not free enough.
	static constexpr std::size_t MAX_TRACKED_TILE_POSITIONS = 65536;

	/// How many senders are drawn at once. Past this the cells are too small to be worth anything, and
	/// each surface costs real memory.
	static constexpr int MAX_SENDERS = 16;

	/// Consecutive undecodable units from one stream before keyframeNeeded() is emitted. VP8 after lost
	/// reference frames fails on every unit until a keyframe arrives, so a run of this length means
	/// waiting will not help. High enough that a single corrupt unit stays a non-event.
	static constexpr int KEYFRAME_REQUEST_AFTER_FAILURES = 10;

	/// While frozen waiting for a keyframe, re-ask after this many dropped inter-frames (about a second
	/// at 30 fps) in case the first request was lost. The server rate-limits relays regardless.
	static constexpr int KEYFRAME_REREQUEST_AFTER_UNITS = 30;

	/// Default for m_staleStreamTimeoutMsec (see there) - generous deliberately: TiledImageEncoder's own
	/// periodic per-tile refresh (see VideoEncoder.h) means a genuinely alive, entirely static screen
	/// share still produces some traffic well inside this window at any ordinary framerate, so the real
	/// risk being guarded against is a false drop of a legitimately quiet stream, not a slow reaction to a
	/// dead one.
	static constexpr int DEFAULT_STALE_STREAM_TIMEOUT_MSEC = 45000;

	/// Default for m_stallRefreshTimeoutMsec (see there). Comfortably longer than TiledImageEncoder's own
	/// 2-second periodic refresh cycle (VideoEncoder.h's FULL_REFRESH_INTERVAL_FRAMES at an ordinary
	/// framerate), so ordinary jitter in when that cycle's next tile happens to land does not itself look
	/// like a stall - but far short of DEFAULT_STALE_STREAM_TIMEOUT_MSEC, which exists to catch a stream
	/// that is not coming back at all, not one that is merely overdue for its next update.
	static constexpr int DEFAULT_STALL_REFRESH_TIMEOUT_MSEC = 4000;

	explicit VideoGrid(QWidget *parent = nullptr);
	~VideoGrid() override;

	/// Shrinks the stale-stream watchdog's timeout (see checkForStaleStreams()) and restarts its poll
	/// timer to match - exposed purely so a test can exercise the real timer-driven path with
	/// QTest::qWait() in a reasonable amount of wall-clock time, rather than either waiting out the real
	/// 45-second default or calling checkForStaleStreams() directly and never actually exercising the
	/// timer wiring it normally runs from. Not meant to be called outside a test.
	void setStaleStreamTimeoutMsecForTesting(int msec);

	/// The stall-refresh sibling of setStaleStreamTimeoutMsecForTesting() above - same reasoning, same
	/// caveat: not meant to be called outside a test. Also restarts the poll timer: it is driven by
	/// whichever of the two timeouts is currently smaller (see applyPollInterval()), and the whole point
	/// of this setter is usually to make the stall threshold the tighter of the two.
	void setStallRefreshTimeoutMsecForTesting(int msec);

	/// How many times relayoutControls() has actually run - real per-tile widget work (setGeometry(),
	/// raise(), sometimes creating a QWidget), unlike the update() a routine tile content change now uses
	/// instead. Exposed purely so a test can prove that a tile updating within an already-laid-out surface
	/// does not pay this cost, rather than trusting a comment that it does not. Not meant to be called
	/// outside a test.
	int relayoutControlsCallCountForTesting() const { return m_relayoutControlsCallCount; }

	/// Which slot the hover bars were last actually applied for, or -1 for none. Exposed so a test can
	/// prove that a hover event does not do its widget work synchronously inside Qt's own event delivery -
	/// see scheduleHoveredBarUpdate() for the crash that property exists to prevent, which is otherwise
	/// invisible from outside this class. Not meant to be called outside a test.
	int hoveredSlotForTesting() const { return m_hoveredSlot; }

	/// How many times the hover update has actually changed any bar's visibility, as opposed to being
	/// called and finding nothing to do. Exposed so a test can prove that a resize - which calls relayout()
	/// and so reaches the hover update on every tick of a splitter drag - does no widget work at all.
	/// Not meant to be called outside a test.
	int hoveredBarAppliedCountForTesting() const { return m_hoveredBarAppliedCount; }

	/// Number of other participants' tiles currently drawable - one per stream, not one per person, since
	/// a sender may hold more than one stream (a camera and a screen, say). A stream not being watched
	/// occupies its cell the moment it is announced, showing a preview placeholder there - it does not
	/// wait on a canvas that, unwatched, will never fill. A stream still being watched but genuinely blank
	/// - announced, but its first tile has not arrived yet - occupies no cell and must not reserve one, or
	/// the grid lays out around an empty square.
	int senderCount() const;

	/// Every distinct session this grid currently holds a surface for, watched or not.
	///
	/// Exposed so the owner can reconcile the grid against who is actually still on the server - this
	/// class deliberately knows nothing about sessions beyond them being opaque ids (see the class
	/// comment), so it cannot tell on its own that one of them has departed. Silence cannot answer that
	/// question either: an unwatched stream is unsubscribed, so receiving nothing from it is its normal
	/// indefinite state rather than evidence of anything (see checkForStaleStreams(), which skips exactly
	/// those for that reason). Only the user list can, which is why this exists.
	std::vector< unsigned int > senderSessions() const;

	/// Everything drawn, including your own camera and your own screen share. This is what decides
	/// whether the panel is worth showing at all.
	int tileCount() const {
		return senderCount() + (m_selfCameraFrame.isNull() ? 0 : 1) + (m_selfScreenFrame.isNull() ? 0 : 1);
	}

	/// The surface accumulated for one of a sender's streams, or a null image if there is none. Exposed
	/// so that the composition can be tested without going through a paint event.
	QImage surfaceFor(unsigned int senderSession, unsigned int streamID) const;

	/// Whether some tile is currently expanded to fill the whole grid - the "click to fullscreen a
	/// stream" behaviour every other video call offers. Exposed so the containing window can, for
	/// instance, know to hide unrelated chrome while a tile fills it.
	bool hasFocusedTile() const { return m_focus != FocusTarget::None; }

	/// Moves a stream out of the grid and into its own picture-in-picture window, or back. Several can be
	/// out at once, each a top-level window with its own taskbar entry. The tile leaves the grid while it
	/// is out - the feed moves, rather than being drawn in two places - and the grid lays out around what
	/// is left.
	void popOutSurface(unsigned int senderSession, unsigned int streamID);
	void popInSurface(unsigned int senderSession, unsigned int streamID);
	bool isPoppedOut(unsigned int senderSession, unsigned int streamID) const;

	/// How many streams are currently in their own window. Exposed for tests.
	std::size_t poppedOutCountForTesting() const { return m_pipWindows.size(); }

	/// What a surface would actually put on screen, which during a replacement's first moments is the
	/// outgoing stream's last frame rather than its own empty canvas. surfaceFor() deliberately still
	/// reports the surface's own picture - the distinction is the point of Surface::heldPicture.
	QImage displayedImageForTesting(unsigned int senderSession, unsigned int streamID) const;

	/// Builds the item to draw over detached video - in practice the Mumble overlay's own user group. The
	/// returned item is handed to a QGraphicsScene, which takes ownership.
	using OverlayItemFactory = std::function< QGraphicsItem *() >;

	/// Brings that item up to date for a given window size: who is talking now, and where the overlay
	/// sits at this size.
	using OverlayItemRefresher = std::function< void(QGraphicsItem *, const QSizeF &) >;

	/**
	 * Teaches this class how to draw the Mumble overlay over a fullscreened or popped-out tile, without
	 * teaching it anything about the overlay itself.
	 *
	 * Injected rather than called directly, for the same reason the rest of this class knows nothing about
	 * the server: the overlay lives behind USE_OVERLAY and reads the user's configuration out of the
	 * global Settings, and depending on either here would drag the whole client in behind it - which is
	 * precisely what lets TestVideoGrid compile this file on its own today. The owner, which already has
	 * both, supplies the two callbacks; with none set there is simply no overlay to offer.
	 */
	void setOverlaySupport(OverlayItemFactory factory, OverlayItemRefresher refresher);

	/// Whether the overlay is drawn over detached video. Set from the persisted preference by the owner,
	/// never decided here.
	void setVideoOverlayEnabled(bool enabled);
	bool videoOverlayEnabled() const { return m_videoOverlayEnabled; }

	/// Whether an overlay can be offered at all - i.e. whether setOverlaySupport() was given anything.
	bool videoOverlayAvailable() const { return static_cast< bool >(m_overlayFactory); }

	/// Creates the overlay item through the injected factory, or null if there is none. Called by the
	/// detached window; public only because that window is a free class in the .cpp rather than a member.
	QGraphicsItem *buildOverlayItem();

	/// Brings an overlay item built above up to date for the given size, through the injected refresher.
	void refreshOverlayItem(QGraphicsItem *item, const QSizeF &size);

public slots:
	/**
	 * Paints one decoded tile into its sender's surface.
	 *
	 * @param encodedTile A complete JPEG, as produced by TiledImageEncoder.
	 */
	void onVideoUnitReceived(unsigned int senderSession, unsigned int streamID, quint64 frameNumber, bool isKeyframe,
							 unsigned int x, unsigned int y, const QByteArray &encodedTile,
							 quint64 captureTimestampUsec = 0);

	/// Shows your own camera in its own permanently reserved cell.
	void setSelfCameraFrame(const QImage &frame);

	/// Stops showing your own camera.
	void clearSelfCameraFrame();

	/// Shows your own screen share in its own permanently reserved cell - a separate one from your
	/// camera's, so sharing both at once shows both, rather than the two fighting over one slot.
	void setSelfScreenFrame(const QImage &frame);

	/// Stops showing your own screen share.
	void clearSelfScreenFrame();

	/// Who is watching your own camera or screen share. Shown as a count on that tile's label, and as a
	/// list from the eye button on its control bar.
	void setOwnViewers(bool screen, const std::vector< Viewer > &viewers);

	/// The volume, in percent, this client plays a sender's screen-share audio at.
	int shareVolumePercent(unsigned int senderSession) const;

	/**
	 * Records the codec and source kind a sender's stream carries, from its VideoState announcement.
	 *
	 * A stream this grid has not seen before claims a cell right away, as an unwatched preview - see
	 * Surface::watching - rather than being subscribed to and decoded immediately.
	 *
	 * @param sourceKind A MumbleProto::VideoState::SourceKind value, used only to label the tile.
	 * @param codec A MumbleProto::VideoState::Codec value.
	 * @param width, height The picture's size as the announcement gives it; 0 if it gives none.
	 */
	void setStreamCodec(unsigned int senderSession, unsigned int streamID, int sourceKind, int codec,
						unsigned int width = 0, unsigned int height = 0);

	/**
	 * Marks one of a sender's streams as watched or not - exactly what clicking its tile's own eyeball
	 * button, or double-clicking its preview placeholder, does. Exposed as its own slot rather than left
	 * as private lambda logic on those two controls, both so the two do not each carry their own copy of
	 * it and so it can be driven directly - by a test, or in principle by anything else that learns a
	 * subscription's state changed by some route other than a click.
	 *
	 * Does nothing if the sender holds no such stream, or is already in the requested state.
	 */
	void setWatching(unsigned int senderSession, unsigned int streamID, bool watching);

	/// setWatching() for every advertised stream at once. Used by remote control (`mumble rpc watchall`).
	void setWatchingAll(bool watching);

	/**
	 * Show or hide every other person's video at once, for the "hide other people's video" preference.
	 *
	 * Hiding keeps the surfaces and stops watching them, rather than dropping them: the streams carry on
	 * being announced and ended as usual, so showing them again puts back exactly who is sharing right
	 * now. Dropping them instead meant un-hiding showed nothing at all until somebody happened to start
	 * a new share, which is not what "show them again" should mean.
	 *
	 * What was being watched when it was hidden starts being watched again when it is shown, if it is
	 * still there.
	 */
	void setRemoteVideoHidden(bool hidden);

	/// Whether that preference is currently suppressing other people's video.
	bool remoteVideoHidden() const { return m_remoteVideoHidden; }

	/**
	 * Decodes VP8, VP9 and H.264 frames on a thread of its own instead of the GUI thread.
	 *
	 * Decoding a 1080p frame and converting it to RGB takes several milliseconds, thirty times a second per
	 * stream watched, and on the GUI thread that competed with painting and input: the window stuttered
	 * while watching a share. The frame ordering, gap and retransmission logic stays on the GUI thread and
	 * hands frames over in order; the decode thread decodes them in that order and sends the pictures back.
	 * When it falls behind, every frame is still decoded (the next is predicted from it) but only the newest
	 * waiting one is converted and painted.
	 *
	 * Off by default, so that tests see a delivered frame painted synchronously. Set before any stream starts.
	 */
	void setThreadedDecoding(bool threaded);

	/// Whether this stream is a screen or window share (rather than a camera, or unknown).
	bool isScreenStream(unsigned int senderSession, unsigned int streamID) const;

	/// (sender session, source kind) of every stream currently being watched.
	std::vector< std::pair< unsigned int, int > > watchedStreams() const;

	/// (sender session, stream id) of every stream currently being watched, for the congestion-control
	/// feedback a viewer reports back to each sender.
	std::vector< std::pair< unsigned int, unsigned int > > watchedStreamKeys() const;

	/// Whether any screen or window share of this sender is being watched - which is what decides whether
	/// that sender's screen-share audio is wanted.
	bool isWatchingScreenOf(unsigned int senderSession) const;

	/// Consumes the server's reply to a local unwatch without removing the advertised stream.
	/// Counts outstanding requests so a delayed reply cannot cancel a subsequent watch.
	bool consumeUnsubscribeAcknowledgement(unsigned int senderSession, unsigned int streamID);

	/**
	 * Sets the name drawn on a sender's tile.
	 *
	 * Passed in rather than looked up, so the grid stays a plain widget over session ids and can be
	 * tested without the client's user model. An unnamed sender is drawn with no label rather than with
	 * a session number, which would mean nothing to anybody looking at it.
	 */
	void setSenderName(unsigned int senderSession, const QString &name);

	/// The name a sender's tile is labelled with, empty if none is known.
	QString senderName(unsigned int senderSession) const;

	/// Drops one of a sender's streams, when that stream ends. Their other streams, if any, are
	/// unaffected - ending a screen share must not blank a still-active camera tile from the same person.
	void removeSender(unsigned int senderSession, unsigned int streamID);

	/// Drops everything belonging to a sender, on disconnect.
	void removeSender(unsigned int senderSession);

	/// Drops everything, on disconnect from the server.
	void clear();

	/// Returns to the normal grid layout, if some tile is currently expanded to fill it. Exposed as its
	/// own slot, distinct from double-clicking, so a window-level "Esc" shortcut or an on-screen button
	/// can leave fullscreen without simulating a click.
	void clearFocusedTile();

signals:
	/// Emitted when a sender appears or disappears, so the containing window can show or hide itself.
	void senderCountChanged(int count);

	/// Emitted when a stream has produced KEYFRAME_REQUEST_AFTER_FAILURES undecodable units in a row,
	/// meaning its decoder has lost the reference frames it needs and only a keyframe can restart it.
	/// The grid has no connection of its own, so acting on this is the owner's job.
	void keyframeNeeded(unsigned int senderSession, unsigned int streamID);

	/// The watch/unwatch button on a remote sender's tile was clicked. The grid has already updated its
	/// own local rendering (blanking the tile to a placeholder, or restoring it); this is what the owner
	/// uses to actually send the VideoSubscribe that makes the server start or stop relaying the stream -
	/// unwatching is a subscription a listener can drop, not something that touches the sender at all.
	void watchToggled(unsigned int senderSession, unsigned int streamID, bool wantToWatch);

	/// The volume slider on a remote sender's screen-share tile moved. 0.0 is silent, 1.0 is unity gain,
	/// up to 2.0 - the grid has no audio of its own to apply this to, so the owner is what forwards it to
	/// whichever buffer is actually playing that sender's screen-share audio.
	void volumeChanged(unsigned int senderSession, float multiplier);

	/// A watched stream stopped producing units for long enough to be treated as dead and dropped - see
	/// checkForStaleStreams(). The grid has already removed its own surface by the time this fires; this
	/// is what lets the owner also withdraw the now-pointless subscription, the same VideoSubscribe(false)
	/// a normal unwatch sends, so the server stops relaying a stream nothing is looking at any more.
	void streamWentStale(unsigned int senderSession, unsigned int streamID);

	/// The detached window's overlay button was pressed. The owner decides what that means and persists
	/// it, then calls setVideoOverlayEnabled() back - this class holds no preference of its own.
	void videoOverlayToggleRequested();

	/// A VP8 frame never arrived at all: ask the sender to re-send it (see MumbleProto::VideoNack).
	/// Partially arrived frames are asked for by ServerHandler, which can see which fragments are missing.
	void retransmitNeeded(unsigned int senderSession, unsigned int streamID, quint64 frameNumber);

	/// Like retransmitNeeded(), for a codec whose frame spans several units (H.264): the units of the frame
	/// to ask for again. Those of its parts that never arrived when some did; when none did, as many as the
	/// stream's recent frames have had, since how many this one had is unknown.
	void unitsRetransmitNeeded(unsigned int senderSession, unsigned int streamID, quint64 frameNumber,
							   const QList< unsigned int > &unitIDs);

protected:
	struct PendingTile {
		quint64 frameNumber = 0;
		unsigned int x      = 0;
		unsigned int y      = 0;
		QImage image;
		bool ready = false;
		/// Set when a newer tile for the same position arrives before this one was decoded: whatever it
		/// would show is already out of date, so the worker skips decoding it and nothing paints it.
		std::atomic< bool > superseded{ false };
	};

	struct Surface {
		QImage canvas;
		/// The picture's size as the stream's announcement gave it, within MAX_SURFACE_WIDTH x MAX_SURFACE_HEIGHT;
		/// empty if it gave none. A tiled picture's canvas starts this big, so filling it in tile by tile does
		/// not enlarge it again and again (growToFit()).
		QSize announcedSize;
		/// How many times growToFit() has enlarged canvas since the stream began.
		int canvasGrowths = 0;
		std::deque< std::shared_ptr< PendingTile > > pendingTiles;
		/// The newest not-yet-applied tile at each position ((x << 32) | y), so an older one can be marked
		/// superseded. Entries are dropped once applied.
		std::unordered_map< std::uint64_t, std::shared_ptr< PendingTile > > pendingByPosition;
		/// Tiles were dropped because decoding could not keep up. One refresh is asked for once the
		/// backlog has drained, rather than one per dropped tile while still overloaded - asking for a
		/// keyframe (every tile at once) from a viewer that is already behind only deepened the overload.
		bool refreshAfterOverload  = false;
		unsigned int senderSession = 0;
		unsigned int streamID      = 0;

		/// MumbleProto::VideoState::Codec. 0 is CODEC_UNKNOWN, whose units are dropped.
		int codec = 0;

		/// MumbleProto::VideoState::SourceKind. 0 is SOURCE_UNKNOWN. Used only to label the tile - a
		/// sender showing a camera and a screen at once needs the two told apart, since they now share
		/// the same name.
		int sourceKind = 0;

		/// Undecodable units in a row, for the keyframeNeeded() threshold. Reset by any success.
		int consecutiveFailures = 0;

		/// Highest frame number successfully decoded, once anything has been. VP8 only: inter-frames
		/// reference their predecessor, so a number that skips ahead means the reference was lost and
		/// the next decode would *succeed* with garbage output - the green-frame artifact - rather
		/// than fail. Gaps therefore freeze the picture until the next keyframe instead of decoding.
		quint64 lastFrameNumber = 0;
		bool hasDecodedFrame    = false;

		/// TiledImage only: the frame number last painted at each tile origin ((x << 32) | y), so a
		/// late tile is refused only where a newer frame has actually painted since - see
		/// onTiledImageTileDecoded(). Bounded by the surface's own tile grid, a few hundred entries at
		/// most, and cleared with the canvas.
		std::unordered_map< std::uint64_t, quint64 > tileFrameNumbers;

		/// Frozen: a gap was seen and only a keyframe may resume decoding. Suppresses repeated
		/// keyframeNeeded spam; dropped units are counted so the request can be repeated if lost.
		bool awaitingKeyframe  = false;
		int unitsWhileAwaiting = 0;

		/// False for a brand new stream - it starts as a greyed-out preview, and only actually decodes
		/// once its tile's eyeball is clicked - and left alone by whatever an existing surface's stream id
		/// changing under it resets, so a resolution or codec change mid-share does not silently revert a
		/// choice the user already made either way. A unit arriving for a stream that is not being watched
		/// is dropped unread - see onVideoUnitReceived() - both because there is nothing to paint it into
		/// right now and because the server is expected to stop sending them shortly after
		/// watchToggled(false) goes out; this is the defensive side of that, not the mechanism itself.
		bool watching                       = false;
		unsigned int pendingUnsubscriptions = 0;

		/// QDateTime::currentMSecsSinceEpoch() the last time a unit arrived for this stream - including
		/// one dropped because the surface was not being watched at the time, and reset again the instant
		/// watching starts, so a stream that sat unwatched for a long time does not look stale the moment
		/// someone finally clicks its eyeball. Read by the stale-stream watchdog in relayout()'s timer -
		/// see checkForStaleStreams() - which exists because a sender whose disconnect the server never
		/// gets to relay (its own crash left the connection in a state nothing here notices) otherwise
		/// leaves its last frame on screen forever: nothing about VideoState(active=false) ever arrives to
		/// remove it, and there is no other signal that the stream is actually gone.
		qint64 lastUnitMsec = 0;

		/// Shown in its own picture-in-picture window instead of in the grid. A popped-out surface holds
		/// no cell here - the point of popping out is that the feed moves somewhere else on the desktop,
		/// not that it is drawn twice - so it is excluded from the layout by occupiesCell().
		bool poppedOut = false;

		/// Held back by the "hide other people's video" preference rather than by anything about the
		/// stream itself. The surface stays, fully tracked, and simply holds no cell - so turning the
		/// preference off puts everyone back immediately instead of waiting for them to announce again.
		bool hiddenByPreference = false;

		/// This surface replaced one that was being watched: the sender changed resolution or turned
		/// their phone mid-share, and neither is expressible within one stream id, so the share restarts
		/// under a new one. Set from the moment the replacement is announced until its first frame
		/// decodes.
		///
		/// While it is set, whatever the viewer was watching the old stream id *with* is kept - the
		/// fullscreen focus, or a picture-in-picture window, both carried over by
		/// repointPresentations() - and the tile keeps its cell. Without it, a rotating phone drops the
		/// viewer back into the grid several times a minute: the presentation was bound to a stream id
		/// that no longer exists, so it was torn down as though the share had ended.
		bool awaitingReplacementPicture = false;

		/// The last picture the surface this one replaced had, kept only until the replacement decodes
		/// a frame of its own.
		///
		/// A rotation costs the viewer a round trip to subscribe plus the wait for the sender's next
		/// keyframe, and a watched surface with no picture paints black. Freezing on the last frame
		/// instead is both less alarming and what this client already does when a VP8 reference goes
		/// missing. Kept apart from canvas rather than copied into it because the two are different
		/// shapes - that is the whole reason the stream was replaced - and anything decoded into a
		/// canvas of the old shape would leave a strip of the old picture beside the new one.
		QImage heldPicture;

		/// The size of the picture releasePicture() freed when watching stopped, so that watching again can
		/// put a black one of that size back - see setWatching().
		QSize releasedPictureSize;

		/// Set once a stall refresh request has gone out for the current silence - see
		/// checkForStaleStreams() - so the same stall does not re-trigger keyframeNeeded() on every poll
		/// between the stall threshold and the much longer stale-drop one. Cleared alongside lastUnitMsec
		/// whenever a real unit actually arrives, so the next stall gets its own fresh request.
		bool stallRefreshRequested = false;

		/// Created only for streams that need it, and destroyed with the stream: a VP8 decoder carries
		/// reference frames, so reusing one across streams would decode new frames against stale state.
		/// Shared rather than owned outright because with threaded decoding a frame being decoded on the
		/// decode thread keeps its decoder alive after the stream has dropped it.
		std::shared_ptr< VpxDecoder > vp8;

		/// Bumped whenever the stream's decoding starts over (a new stream id or codec, or stopping watching),
		/// so that a frame decoded on the decode thread for what came before is not painted.
		std::uint64_t decodeEpoch = 0;

		/// Playout (threaded decoding only - see presentFrame()): each frame is shown at its capture time
		/// plus the stream's smallest recent transit delay plus a buffer, rather than the moment it is
		/// decoded, so that frames that arrive bunched together - typically right after a lost one is
		/// re-sent - are shown at the pace they were captured instead of as a pause followed by a jump.
		///
		/// How deep that buffer is, is measured rather than fixed: see PlayoutDelayEstimator.
		struct Playout {
			/// Capture time (sender's clock, microseconds) by frame number, recorded on arrival.
			std::map< quint64, quint64 > captureUsec;
			/// The smallest recent transit delay, and how long a frame should be held on top of it.
			PlayoutDelayEstimator delay;
			struct Pending {
				QImage image;
				unsigned int x = 0;
				unsigned int y = 0;
				qint64 dueMsec = 0;
			};
			/// Decoded frames waiting for their time, by frame number.
			std::map< quint64, Pending > queue;
		} playout;
		/// Frames handed to the decode thread and not yet decoded. A frame that is not the last one waiting
		/// is decoded without being converted to an image: it would be replaced before anyone saw it.
		std::shared_ptr< std::atomic< int > > decodesInFlight = std::make_shared< std::atomic< int > >(0);

#ifdef USE_H264
		/// H.264 goes through the same in-order, hold-and-retransmit path as VP8 (the vp8* members below),
		/// once its parts have been joined into whole frames here.
		std::shared_ptr< H264Decoder > h264;
		H264FrameAssembler h264Parts;
		/// Parts the most recent complete frame had, for asking after a frame of which nothing arrived.
		unsigned int h264RecentPartCount = 1;
#endif

		/// VP8 frames that arrived after a gap, held (by frame number) while the frames missing before them
		/// are re-sent - see onVp8UnitReceived(). Without this every lost frame froze the picture until a
		/// keyframe, which at a couple of percent packet loss meant a frozen camera most of the time.
		struct HeldVp8Unit {
			QByteArray payload;
			unsigned int x = 0;
			unsigned int y = 0;
		};
		std::map< quint64, HeldVp8Unit > vp8Held;
		/// When the current gap started (0: no gap), and the highest frame retransmission was asked for.
		qint64 vp8GapSinceMsec      = 0;
		quint64 vp8RequestedThrough = 0;
		/// Gaps this stream has had that retransmission closed, and that it did not. A server or sender that
		/// predates retransmission never answers; once a few gaps have all gone unanswered, gaps go straight
		/// to a keyframe request as before rather than holding the picture for nothing first.
		unsigned int vp8GapsRecovered = 0;
		unsigned int vp8GapsAbandoned = 0;

		/// MUMBLE_VIDEO_STATS: what this stream did since the last logStats() line. The newest* and
		/// lastPaintMsec fields carry across lines; the rest are per line.
		struct Stats {
			quint64 units                    = 0;
			quint64 tilesPainted             = 0;
			quint64 framesPainted            = 0;
			quint64 keyframeRequestsOverload = 0;
			quint64 keyframeRequestsLoss     = 0;
			quint64 keyframeRequestsFailure  = 0;
			quint64 newestUnitFrame          = 0;
			quint64 newestPaintedFrame       = 0;
			qint64 lastPaintMsec             = 0;
			qint64 maxPaintGapMsec           = 0;

			/// Capture time (the sender's clock, microseconds) by frame number, for the latency below.
			/// Separate from Surface::Playout::captureUsec, which looks like it would do: that one only
			/// exists for whole-frame codecs decoded on a thread, and is consumed as frames are shown. This
			/// one is filled for every codec whenever MUMBLE_VIDEO_STATS is set, and for nothing else.
			std::map< quint64, quint64 > captureUsecByFrame;

			/// The smallest (arrival - capture) seen in this ten-second window and in the one before it.
			///
			/// A capture timestamp is microseconds since the sending capture source started, not a wall
			/// clock, so (arrival - capture) is a real delay plus a large arbitrary constant. The smallest
			/// value seen is the best available estimate of that constant plus the minimum transit, and
			/// subtracting it is what turns the samples below into a figure anyone can compare. Windowed,
			/// so that two drifting clocks are followed instead of the minimum being pinned for the life of
			/// the stream - the same reasoning, and the same ten seconds, as Playout above.
			qint64 arrivalFloorWindowStartMsec = 0;
			qint64 arrivalFloorMsec            = std::numeric_limits< qint64 >::max();
			qint64 previousArrivalFloorMsec    = std::numeric_limits< qint64 >::max();

			/// How long each frame since the last log line waited between arriving and being painted, in
			/// milliseconds above the floor above: decoding, the playout buffer's deliberate wait, and
			/// whatever else the GUI thread was busy with. One sample per frame, taken when its first tile
			/// lands - the moment the frame became visible.
			///
			/// This is the receiver's share of glass-to-glass, and it cannot be the whole of it: the
			/// camera's exposure, the monitor's own pipeline and the capture-to-send time on the other
			/// machine are all outside anything this process can see. It is the part this code controls,
			/// and so the part a change here moves.
			std::vector< qint64 > paintDelayMsec;
		} stats;
	};

	/// VP8 frames are held this long, and at most this many, waiting for a re-sent predecessor before the
	/// gap is given up on and a keyframe asked for instead.
	/// Long enough for a re-send to arrive when the request itself had to be retransmitted by TCP (200 ms at
	/// the least) on top of the round trip; still a fraction of what waiting for a keyframe costs.
	static constexpr qint64 VP8_HOLD_MSEC     = 700;
	static constexpr std::size_t MAX_VP8_HELD = 30;
	/// How old a gap is before frames still missing from it are asked for whole. Longer than a fragment
	/// request and its answer take (VIDEO_NACK_DELAY_USEC plus a round trip), so a frame that is only partly
	/// arrived is completed by the reassembler's own request instead of being re-sent in full.
	static constexpr qint64 VP8_WHOLE_FRAME_REQUEST_MSEC = 100;

	/// The VP8 half of onVideoUnitReceived(): continuity, holding across a gap, and decoding in order.
	void onVp8UnitReceived(std::uint64_t key, Surface &surface, quint64 frameNumber, bool isKeyframe, unsigned int x,
						   unsigned int y, const QByteArray &payload);
	/// Decodes one VP8 unit and paints it. Returns whether it decoded.
	bool decodeVp8Unit(std::uint64_t key, Surface &surface, quint64 frameNumber, unsigned int x, unsigned int y,
					   const QByteArray &payload);
	/// Decodes held frames that are now next in line.
	void drainHeldVp8(std::uint64_t key, Surface &surface);
	/// Restarts the hold deadline after the picture has moved on, if another gap is still open.
	void noteVp8Progress(Surface &surface);
	/// Creates the stream's decoder for its codec if needed. False when it cannot decode the codec.
	static bool prepareDecoder(Surface &surface);
	/// A frame back from the decode thread: shown (see presentFrame()), unless its stream has started over.
	void onFrameDecoded(std::uint64_t key, std::uint64_t epoch, quint64 frameNumber, unsigned int x, unsigned int y,
						bool decoded, const QImage &image);
	/// Shows a decoded frame at its playout time: now if that has passed (or the frame has no capture time),
	/// otherwise when m_playoutTimer gets to it.
	void presentFrame(std::uint64_t key, Surface &surface, quint64 frameNumber, unsigned int x, unsigned int y,
					  const QImage &image);
	/// Shows every queued frame whose time has come, and re-arms m_playoutTimer for the next one.
	void flushPlayout();
	/// Drops a stream's playout state when its decoding starts over.
	static void resetPlayout(Surface &surface);
	/// Frees an unwatched stream's decoded picture and decoder - see setWatching().
	static void releasePicture(Surface &surface);

	/// Frames waiting in the playout queue, at most, before the oldest is shown regardless.
	static constexpr std::size_t MAX_PLAYOUT_QUEUE = 30;
	/// Bytes of decoded image the playout queue of one surface may hold before the oldest is shown
	/// regardless - a memory ceiling the frame count alone does not give, since one frame is a tile for
	/// TiledImage but a whole decoded picture (up to MAX_SURFACE_WIDTH x MAX_SURFACE_HEIGHT x 4, ~33 MB)
	/// for VP8/VP9/H.264. At 30 frames that is ~1 GB per surface, so a few watched 4K shares could pin
	/// many gigabytes. 256 MB keeps the full 30-frame depth for every resolution up to 1080p and caps a
	/// 4K stream's buffer at ~8 frames, which is still a deeper jitter buffer than playout ever needs.
	static constexpr std::size_t MAX_PLAYOUT_QUEUE_BYTES = 256 * 1024 * 1024;
	QTimer *m_playoutTimer                         = nullptr;
	/// Fails a decode: after KEYFRAME_REQUEST_AFTER_FAILURES in a row, asks for a keyframe.
	void noteDecodeFailure(Surface &surface);

	QThread *m_decodeThread = nullptr;
	QObject *m_decodeWorker = nullptr;
	/// Asks for a frame that never arrived again, the way its codec needs (retransmitNeeded() or
	/// unitsRetransmitNeeded()).
	void requestRetransmit(Surface &surface, quint64 frameNumber);
#ifdef USE_H264
	/// One part of an H.264 frame: joined with the rest, then handed to onVp8UnitReceived() as a whole.
	void onH264PartReceived(std::uint64_t key, Surface &surface, quint64 frameNumber, bool isKeyframe,
							unsigned int index, unsigned int count, const QByteArray &part);
#endif

	/// How many frames' capture times are held for the latency measurement, and how many samples are
	/// kept between log lines. Both are far above a two-second window at any frame rate anyone shares at;
	/// they exist so that stats left on in a client nobody is looking at cannot grow without limit.
	static constexpr std::size_t MAX_LATENCY_FRAMES  = 256;
	static constexpr std::size_t MAX_LATENCY_SAMPLES = 4096;

	/// How long the arrival floor is measured over before the window rolls. See Stats::arrivalFloorMsec:
	/// the same ten seconds Playout uses, for the same reason.
	static constexpr qint64 ARRIVAL_FLOOR_WINDOW_MSEC = 10000;

	/// MUMBLE_VIDEO_STATS: records a tile about to be painted for frame @p frameNumber.
	void noteStatsPaint(Surface &surface, quint64 frameNumber);
	/// MUMBLE_VIDEO_DUMP_RX: saves a decoded whole frame, for the benchmark's picture-quality
	/// comparison against the sender's own copy of the same frame number. See VideoFrameDump.
	void dumpPaintedFrame(const Surface &surface, quint64 frameNumber, const QImage &image);

	/// MUMBLE_VIDEO_STATS: one log line per watched stream, then resets the per-line counters.
	void logStats();
	QTimer *m_statsTimer = nullptr;

	/// Combines a sender and their stream into one lookup key. A sender may hold several streams open at
	/// once (camera, screen, screen audio), and nothing about the surfaces themselves may be conflated
	/// across them - least of all a VP8 decoder's reference frames.
	static std::uint64_t surfaceKey(unsigned int senderSession, unsigned int streamID) {
		return (static_cast< std::uint64_t >(senderSession) << 32) | streamID;
	}

	/// The layout paintEvent() and hit-testing both need: how many drawable tiles there are right now and
	/// which columns/rows they form a roughly-square arrangement out of. Shared so a click can never land
	/// on a different cell than the same point was last painted into. Declared up here, ahead of its
	/// first use below, rather than down with the rest of the layout helpers - a member function
	/// declaration (unlike one defined inline) needs a nested type to already be visible at that point in
	/// the class body, not merely somewhere else in it.
	struct Layout {
		int count      = 0;
		int columns    = 0;
		int rows       = 0;
		int cellWidth  = 0;
		int cellHeight = 0;

		// Spotlight layout (a tile enlarged in place): the slot that fills the top area, and the bottom
		// thumbnail strip the rest share. -1 leaves the ordinary square grid above. See currentLayout().
		int spotlightSlot  = -1;
		int areaWidth      = 0;
		int bigHeight      = 0;
		int stripHeight    = 0;
		int stripCellWidth = 0;
	};

	Layout currentLayout() const;

	/// Which slot index (see Layout) a point falls in, or -1 if it is outside every cell - the margins
	/// around a letterboxed picture, or simply past the last occupied cell in an incomplete row.
	int slotAt(const QPoint &point, const Layout &layout) const;

	/// The pixel rect of one slot in the given layout - shared by paintEvent()'s drawing and
	/// relayoutControls()'s widget placement so a tile's picture and its own control bar can never
	/// disagree about where the tile actually is.
	static QRect cellRect(const Layout &layout, int slot);

	/// Where a picture of the given size lands inside a cell: centred, letterboxed, never distorted. Shared
	/// by paintEvent() and markTileDirty() so a dirty tile is mapped to exactly the pixels it is painted into.
	static QRect pictureRect(const QRect &cell, const QSize &imageSize);

	/// Repaints of the grid are coalesced to at most one per GRID_REPAINT_INTERVAL_MSEC. Qt's own update()
	/// coalescing only collapses requests made within one turn of the event loop, and each incoming tile is
	/// its own turn, so without this a screen share repainted the grid once per tile. 16 ms, so that a share
	/// sent at 60 fps is also shown at 60: at 33 ms the grid itself was the cap, at 30 fps - and at 21 fps
	/// on Windows, which rounds an ordinary timer up to its 15.6 ms tick (hence a precise timer). A stream
	/// sent at 30 fps still costs 30 repaints a second; the interval only bounds how close two can be.
	static constexpr int GRID_REPAINT_INTERVAL_MSEC = 16;

	/// Queues the given widget rect for the next coalesced repaint.
	void scheduleGridRepaint(const QRect &dirty);

	/// Queues just the patch of the cell that a tile at (x, y) of the given picture covers.
	void markTileDirty(const QRect &cell, const QSize &imageSize, const QRect &tileRect);

	void flushGridRepaint();

	QTimer *m_gridRepaintTimer = nullptr;

	/// Accumulated since the last coalesced repaint, in widget pixels.
	QRegion m_gridDirty;

	// std::map, not QHash or std::unordered_map. QHash requires its values to be copyable, and a Surface
	// owns its decoder through a unique_ptr, which makes it move-only. std::map over std::unordered_map
	// specifically: paintEvent() below assigns each surface's grid cell by iteration order, and unordered
	// iteration order is not stable across inserts/erases - toggling any one stream, including your own,
	// could silently reshuffle every other sender's cell in the same repaint. A sorted map's order depends
	// only on the keys present, never on insertion/erasure history, so a sender's cell only moves when the
	// set of visible senders actually changes - and the map is capped at MAX_SENDERS entries, so the
	// O(log n) it costs over a hash map is not worth worrying about.
	std::map< std::uint64_t, Surface > m_surfaces;
	/// Tiles queued for decoding, in total and per stream, before new ones are dropped. A queue this deep
	/// is already a couple of full 1080p frames behind; letting it grow further only makes the picture
	/// lag further behind the sender rather than recover.
	static constexpr std::size_t MAX_PENDING_TILE_DECODES = 256;
	/// Whole frames of one stream waiting for the decode thread before the stream is frozen until a
	/// keyframe. Each is held in memory until its turn, and the thread already stops converting frames
	/// at eight behind (see decodeVp8Unit()), so this is only reached by a stream that costs more to
	/// decode than to send - two seconds of it, at thirty frames a second.
	static constexpr int MAX_DECODES_IN_FLIGHT = 64;
	std::size_t m_pendingTileDecodes                      = 0;
	void applyReadyTiles(unsigned int senderSession, unsigned int streamID);

	/// What to actually paint for a surface: its own picture, or, in the gap between a replacement being
	/// announced and its first frame arriving, the picture of the stream it replaced. See
	/// Surface::heldPicture.
	static const QImage &displayImage(const Surface &surface) {
		return surface.canvas.isNull() ? surface.heldPicture : surface.canvas;
	}

	/**
	 * Whether a surface takes up a cell in the grid.
	 *
	 * The single answer for every walk over m_surfaces, because several of them - paintEvent(),
	 * relayoutControls(), updateHoveredBarImpl(), slotForSurface(), surfaceAtSlot() and
	 * mouseDoubleClickEvent() - go through the surfaces in the same order and index the result against the
	 * same layout. A walk that disagreed with the others about which surfaces count would line slots up
	 * against the wrong tiles, which is how a control bar ends up over somebody else's picture.
	 *
	 * Two reasons not to occupy one. Watched-but-blank is the brief race between asking to watch a stream
	 * and its first frame decoding, and reserving a cell for it would lay the grid out around an empty
	 * square; unwatched is not that case, since a preview placeholder is shown there immediately. And a
	 * popped-out surface has moved to its own window.
	 *
	 * A surface replacing a watched one is the exception to watched-but-blank: it is blank only until
	 * the restarted share's first frame arrives, and it already has the previous stream's cell. Letting
	 * it fall out and back in reflows the whole grid twice per rotation.
	 */
	static bool occupiesCell(const Surface &surface) {
		return !surface.poppedOut && !surface.hiddenByPreference
			   && !(surface.watching && surface.canvas.isNull() && !surface.awaitingReplacementPicture);
	}

	/// Number of distinct senders currently holding at least one surface, regardless of how many streams
	/// each holds. What MAX_SENDERS actually bounds: the cap exists to stop the grid drawing more people
	/// than a cell size can make worthwhile, not to stop one person from sharing a camera and a screen.
	std::size_t distinctSenderCount() const;

	/// Drawn on a sender's tile. Kept apart from Surface because a name belongs to the person, not to any
	/// one of their streams.
	std::unordered_map< unsigned int, QString > m_senderNames;

	/// Where this viewer last left each sender's screen-share volume slider, in percent, so stopping and
	/// restarting a share - a new stream and a new tile - does not reset it. Per person, like the name.
	std::unordered_map< unsigned int, int > m_shareVolumePercent;

	/// A viewer who was watching a sender's camera or screen keeps watching it across a clean toggle:
	/// when the stream ends its (senderSession, sourceKind) is recorded here against a deadline
	/// RESUME_WATCH_GRACE_MSEC away - monotonic, so that an NTP correction or a resume from suspend
	/// cannot expire a toggle that happened a moment ago nor hold one open long past the window - and
	/// a new stream from the same sender of the same kind announced before that deadline expires starts
	/// watched rather than as a placeholder the viewer has to click again. Distinct from the resume that
	/// setStreamCodec already does when the *old* surface is still present (its end never arrived): this
	/// covers the ordinary case where the end did arrive and the surface is already gone. Keyed on
	/// sourceKind (camera vs screen) so resuming a camera does not resume a screen the viewer had closed.
	std::map< std::pair< unsigned int, int >, QDeadlineTimer > m_recentlyWatched;

	/// How long after a watched stream ends a same-sender, same-kind restart still auto-resumes. Long
	/// enough to cover a deliberate off/on toggle, short enough that watching is not silently re-armed
	/// minutes later when the sender happens to share again for an unrelated reason.
	static constexpr qint64 RESUME_WATCH_GRACE_MSEC = 12000;

	/// Your own camera and your own screen share, kept apart both from m_surfaces (they have no session)
	/// and from each other (see the class comment for why they used to share one slot, and why that was
	/// a bug worth fixing rather than a limitation worth documenting).
	QImage m_selfCameraFrame;
	QImage m_selfScreenFrame;

	/// What, if anything, is expanded to fill the whole grid instead of taking its usual cell.
	enum class FocusTarget { None, SelfCamera, SelfScreen, Surface };

	FocusTarget m_focus = FocusTarget::None;

	/// Meaningful only when m_focus == FocusTarget::Surface. Not cleared when focus moves away from
	/// Surface, so nothing has to reset it defensively - the enum tag is the source of truth for whether
	/// it means anything right now.
	std::uint64_t m_focusedSurfaceKey = 0;

	/// Spotlight: a tile the viewer single-clicked to enlarge in place. It fills the top of the grid while the
	/// rest shrink into a thumbnail strip along the bottom (Discord's focus view). Independent of m_focus, which
	/// is the separate fullscreen/pop-out window; None is the ordinary equal grid. The surface key is meaningful
	/// only when m_spotlight == Surface, like m_focusedSurfaceKey above.
	FocusTarget m_spotlight             = FocusTarget::None;
	std::uint64_t m_spotlightSurfaceKey = 0;

	/// A single click spotlights and a double click fullscreens, and the first of a double click arrives as a
	/// single click - so a click's spotlight is deferred by the double-click interval and cancelled if a double
	/// click follows (see mouseReleaseEvent()/mouseDoubleClickEvent()). What the deferred click would spotlight.
	QTimer *m_spotlightClickTimer       = nullptr;
	FocusTarget m_pendingSpotlight      = FocusTarget::None;
	std::uint64_t m_pendingSpotlightKey = 0;

	/// The slot the spotlighted tile occupies in the current walk order, or -1 if nothing is spotlighted or the
	/// spotlighted tile is gone. Drives the spotlight branch of currentLayout(), cellRect() and slotAt().
	int spotlightSlotIndex() const;

	/// The spotlight identity - the focus tag and, for a surface, its key - of the tile at the given slot.
	void spotlightTileAtSlot(int slot, FocusTarget &target, std::uint64_t &key) const;

	/// Applies the single click deferred in mouseReleaseEvent(): spotlights m_pendingSpotlight, or clears the
	/// spotlight if that tile is already the one spotlighted.
	void applyPendingSpotlight();

	/// See setOverlaySupport(). Both null unless an owner supplied them.
	OverlayItemFactory m_overlayFactory;
	OverlayItemRefresher m_overlayRefresher;

	/// See setVideoOverlayEnabled().
	bool m_videoOverlayEnabled = false;

	/// The always-on control strip drawn across the bottom of a tile. One real QWidget (not hand-painted)
	/// so its buttons and slider get ordinary click/drag handling for free; positioned by relayoutControls()
	/// to sit at the bottom of whatever cell rect the tile currently occupies, which changes every time the
	/// layout does. fullscreenButton exists on every tile, own or remote; watchButton and volumeSlider are
	/// only ever non-null on a remote sender's tile, and volumeSlider only on one carrying a screen share.
	struct TileControlBar {
		QWidget *bar                  = nullptr;
		QToolButton *fullscreenButton = nullptr;

		/// Opens the tile in its own movable, resizable window instead of filling the monitor. Exists on
		/// every tile, own or remote, alongside fullscreenButton.
		QToolButton *popOutButton = nullptr;
		QToolButton *watchButton      = nullptr;
		/// On your own tiles: how many are watching, and who, on click.
		QToolButton *viewersButton = nullptr;
		QSlider *volumeSlider         = nullptr;
		/// Speaker icon left of the slider: shows the level at a glance, and mutes/unmutes on click.
		QToolButton *muteButton = nullptr;
		/// The slider's value as a percentage, right of it.
		QLabel *volumeLabel = nullptr;

		/// bar owns fullscreenButton/watchButton/volumeSlider through Qt's own parent-child ownership - they
		/// are all constructed with bar as their parent - but bar itself is a plain QWidget*, not something
		/// Qt destroys on its own just because this struct goes away. Without this, every place a
		/// TileControlBar is destroyed (relayoutControls() dropping a bar for a stream that ended,
		/// m_ownCameraControls/m_ownScreenControls.reset(), clear() on disconnect) orphaned the widget
		/// instead: still alive, still parented to VideoGrid, still fully wired to its signal/slot
		/// connections, just no longer tracked or positioned by anything - a real, unbounded leak across a
		/// session with any amount of stream churn. deleteLater() rather than a direct delete: this runs
		/// from inside relayoutControls(), reachable from a bar's own button's clicked() handler by way of
		/// setWatching(), and a widget must never be deleted out from under an event still being delivered
		/// to it.
		~TileControlBar() {
			if (bar) {
				bar->deleteLater();
			}
		}
	};

	/// Resets m_focus to None if whatever it currently points at no longer has anything to show - a
	/// stream that ended, or one just unwatched from its own control bar. Called from both relayout() and
	/// paintEvent(), so a bar's geometry and the picture actually painted can never disagree about
	/// whether something is still focused.
	void validateFocus();

	std::unique_ptr< TileControlBar > m_ownCameraControls;
	std::unique_ptr< TileControlBar > m_ownScreenControls;
	std::map< std::uint64_t, std::unique_ptr< TileControlBar > > m_remoteControls;

	/// See setOwnViewers().
	std::vector< Viewer > m_ownCameraViewers;
	std::vector< Viewer > m_ownScreenViewers;
	/// Brings an own tile's eye button in line with its viewer list.
	void refreshViewersButton(TileControlBar *controls, const std::vector< Viewer > &viewers);
	/// "You (screen)", plus how many are watching when anyone is. What the fullscreen window shows; the
	/// grid shows the plain name and ownWatcherBadge() instead.
	QString ownTileLabel(bool screen) const;
	/// "👁 N": how many are watching an own tile, painted on it at all times - not only in its hover bar.
	QString ownWatcherBadge(bool screen) const;

	/// Whether the cursor is currently over this widget at all, and where - see updateHoveredBar(). A
	/// plain QWidget*, not a smart pointer to a locally-defined type: FullscreenVideoWindow is declared in
	/// VideoGrid.cpp, not here, and it is parented to this widget, so Qt's own parent/child ownership is
	/// what actually destroys it - this pointer never has to.
	bool m_mouseInside = false;
	QPoint m_lastMousePos;
	QWidget *m_fullscreenWindow = nullptr;

	/// A picture-in-picture window, with the surface key its content callbacks read.
	///
	/// The key is held indirectly, through a pointer the callbacks share with this map, because it can
	/// change underneath the window: a sender who turns their phone restarts the share under a new
	/// stream id, and the window has to follow the stream rather than go down with the old id. Captured
	/// by value instead, every callback would keep looking up a surface that no longer exists and the
	/// window would paint black for as long as it stayed open.
	struct PipWindow {
		/// Parentless top-level window, so Qt's parent-child ownership does not own it and it is deleted
		/// explicitly - by popInSurface(), by whatever removes the surface, and, for any still open,
		/// by ~VideoGrid(), which has to because the callbacks below read the grid. A plain QWidget*
		/// because FullscreenVideoWindow is declared in VideoGrid.cpp, not here.
		QWidget *window = nullptr;
		std::shared_ptr< std::uint64_t > key;
	};

	/// The picture-in-picture windows, keyed by the surface each one currently shows.
	std::map< std::uint64_t, PipWindow > m_pipWindows;

	/// See dumpPaintedFrame(). Empty in every build that is not being benchmarked.
	QString m_frameDumpDirectory = VideoFrameDump::receiverDirectory();

	/// See setRemoteVideoHidden(). Applied to surfaces as they are announced, so a share that starts
	/// while this is on is hidden too rather than appearing for a moment.
	bool m_remoteVideoHidden = false;

	/// What was being watched when hiding began, to start watching again when it ends.
	std::vector< std::uint64_t > m_watchedBeforeHidden;

	/// Hands whatever is presenting oldKey over to newKey: the picture-in-picture window showing it, the
	/// fullscreen focus, or both.
	///
	/// For the one case where a surface is replaced rather than ended - the same sender announcing
	/// another stream of the same kind, which is how a resolution or orientation change reaches us.
	/// Everything else about the old stream is deliberately dropped, decoder included; what the viewer
	/// chose to watch, and where, is the part worth keeping.
	void repointPresentations(std::uint64_t oldKey, std::uint64_t newKey);

	/// popInSurface() by key, for the callback a window holds: its stream id can change while it is
	/// open, so it cannot capture one.
	void popInSurfaceByKey(std::uint64_t key);

	/// Closes a picture-in-picture window and clears the surface's flag, without the relayout()
	/// popInSurface() does - for the paths that are already going to lay out, or are tearing everything
	/// down anyway.
	void destroyPipWindow(std::uint64_t key);

	/// Hands a changed rectangle of a surface to its picture-in-picture window, if it has one. Same
	/// per-tile rectangle the fullscreen window gets, for the same reason: repainting a whole window for
	/// every 128-pixel tile is what made watching a share expensive in the first place.
	void notifyPipContentChanged(std::uint64_t key, const QRect &changed);

	/// The slot index (see Layout) updateHoveredBar() last actually showed a bar for, or -1 if none.
	/// mouseMoveEvent() checks this before calling updateHoveredBar() at all: Qt delivers a move event for
	/// every pixel the cursor crosses while gliding across the grid, far more often than the hovered tile
	/// actually changes, and redoing every bar's show/hide on each one is a real, measurable amount of
	/// wasted widget churn for something that produces no visible difference most of the time it runs.
	int m_hoveredSlot = -1;

	/// The slot the left button went down in, for mouseReleaseEvent() to compare against; -1 otherwise.
	int m_pressedSlot = -1;

	/// When a single click last started watching a placeholder, so mouseDoubleClickEvent() can tell the
	/// second half of that same double-click apart from a genuine request to fullscreen whatever tile has
	/// since reflowed into the clicked slot. 0 if never.
	qint64 m_lastClickWatchMsec = 0;

	/// Set for the duration of a relayout() call, and checked at its own start: several paths reach here
	/// synchronously from inside another relayout() already in progress - most notably, the video dock
	/// becoming visible for the first time can synchronously fire this widget's own resizeEvent() before
	/// the relayout() that triggered it has returned. relayoutControls() creates and destroys real
	/// QWidgets; letting two passes of it interleave is exactly the kind of Qt reentrancy that already
	/// caused two access violations earlier in this class's history. The in-progress pass already reflects
	/// whatever state change asked for the nested one, so skipping the nested call loses nothing.
	bool m_relayoutInProgress = false;

	/// Set for the duration of updateHoveredBar()'s real work (see updateHoveredBarImpl()), and checked at
	/// its own start - the same reentrancy pattern as m_relayoutInProgress above, for a second, independent
	/// way this class learned Qt can call back into itself: toggling a control bar's visibility from inside
	/// an enter/leave event can make Qt redeliver a synthetic one for this widget before the outer call
	/// returns, which without this guard recursed until the stack overflowed - see updateHoveredBar()'s own
	/// comment for the full mechanism and how it was actually caught.
	bool m_updatingHoveredBar = false;

	/// Polls for streams that have gone quiet - see checkForStaleStreams(). A plain periodic timer rather
	/// than something scheduled per-stream: the check itself is cheap (a linear scan of a map capped at
	/// MAX_SENDERS entries), and a single shared timer needs no bookkeeping to add or remove as streams
	/// come and go.
	QTimer *m_staleCheckTimer = nullptr;

	/// See DEFAULT_STALE_STREAM_TIMEOUT_MSEC and setStaleStreamTimeoutMsecForTesting(). A runtime value
	/// rather than a compile-time constant purely for that testability - nothing in ordinary use ever
	/// changes it from the default.
	int m_staleStreamTimeoutMsec = DEFAULT_STALE_STREAM_TIMEOUT_MSEC;

	/// See DEFAULT_STALL_REFRESH_TIMEOUT_MSEC and setStallRefreshTimeoutMsecForTesting().
	int m_stallRefreshTimeoutMsec = DEFAULT_STALL_REFRESH_TIMEOUT_MSEC;

	/// (Re)starts m_staleCheckTimer at a tenth of whichever of m_staleStreamTimeoutMsec and
	/// m_stallRefreshTimeoutMsec is smaller. Both setters above call this rather than deriving the
	/// interval from the stale timeout alone: the stall threshold is the shorter of the two by design
	/// (see DEFAULT_STALL_REFRESH_TIMEOUT_MSEC's doc comment), and a poll interval derived only from the
	/// longer one can be coarser than the shorter threshold it is supposed to be catching - at the
	/// defaults, 4500ms polls against a 4000ms stall threshold, which lets a stall run up to ~8.5s before
	/// it is ever noticed instead of the intended ~4s.
	void applyPollInterval();

	/// See relayoutControlsCallCountForTesting(). Incremented at the top of relayoutControls() itself, so
	/// it counts every real call regardless of which of relayout()'s several call sites reached it.
	int m_relayoutControlsCallCount = 0;

	/// Drops a watched stream nothing has arrived for in m_staleStreamTimeoutMsec, exactly as if its
	/// sender's VideoState(active=false) had arrived - because for the case this exists to catch, no such
	/// message ever will. A sender's own client crashing does not, by itself, guarantee the server notices
	/// promptly: TCP teardown depends on the OS actually closing the socket, which a crash that leaves the
	/// process in a non-terminating state (still generating a crash dump, say, or stuck behind a debugger
	/// prompt nobody is there to dismiss) can leave undone indefinitely - and until the server notices, it
	/// has nothing to relay to anyone else, so no client-side fix downstream of that message can help
	/// either. This is the belt-and-suspenders alternative: judge staleness from silence on the stream
	/// itself, not from being told it ended.
	void checkForStaleStreams();

	/// Builds a bar with just a fullscreen button - what every own tile gets.
	std::unique_ptr< TileControlBar > makeOwnControlBar(FocusTarget target);

	/// Builds a bar with a fullscreen button, a watch/unwatch button, and - only when hasAudio - a volume
	/// slider, wired to emit watchToggled()/volumeChanged() for the given (senderSession, streamID).
	std::unique_ptr< TileControlBar > makeRemoteControlBar(unsigned int senderSession, unsigned int streamID,
														   bool hasAudio);

	/// Positions every control bar to match the tile currently occupying each cell - creating bars for
	/// tiles that just gained one, destroying them for tiles that are gone, and moving the rest to
	/// wherever the current layout puts their cell. Bars are positioned but left hidden here; whether one
	/// is actually visible is entirely updateHoveredBar()'s job, called right after this by relayout().
	///
	/// Deliberately never called from paintEvent(): creating or showing a QWidget can, in general, pump
	/// enough of the event queue to re-enter painting on its parent - and doing that while this widget's
	/// own QPainter is still alive is exactly the kind of reentrancy Qt's docs warn painting must never
	/// risk. relayout() below is the single call site every state change goes through instead, precisely
	/// so control-bar bookkeeping and repainting can never interleave.
	void relayoutControls(const Layout &layout);

	/// Shows the control bar for whichever tile the cursor is currently over, and hides every other one -
	/// bars are hover-reveal, not always-on, so a tile's picture is not permanently sitting under a
	/// translucent strip nobody is interacting with. Uses m_mouseInside/m_lastMousePos rather than an
	/// event's own position, since this also has to re-run whenever the layout changes under a stationary
	/// cursor - a tile appearing or disappearing elsewhere can move the cell the cursor is already over.
	///
	/// Guarded against reentrancy (see m_updatingHoveredBar) - the actual work is updateHoveredBarImpl().
	/// Showing or hiding a bar QWidget positioned exactly under the cursor can make Qt recompute what is
	/// now topmost there and redeliver a synthetic Enter/Leave to this widget as part of that, which calls
	/// straight back into enterEvent()/leaveEvent() and this function again before the outer call has
	/// returned - and because each pass toggles the same bar's visibility, nothing about that recursion
	/// bottoms out on its own. Confirmed with gdb after a real, reproducible crash report ("as soon as
	/// somebody shares their webcam"): a run of exactly this ran to a genuine stack overflow over 7000
	/// frames deep before the process died, silently and with no crash dump - a stack overflow that deep
	/// can outrun the OS's own fault-reporting machinery, which is why nothing short of a debugger attached
	/// in advance ever caught it. relayout()'s m_relayoutInProgress guard does not cover this: it only
	/// protects relayout()'s own call chain, and enterEvent()/leaveEvent()/mouseMoveEvent() all call this
	/// directly, bypassing that guard entirely.
	void updateHoveredBar();

	/// The actual work of updateHoveredBar(), pulled out so the reentrancy guard has one place to wrap
	/// regardless of which of this function's several early returns is taken.
	void updateHoveredBarImpl();

	/// Whether a tile's stream-volume slider currently has the mouse. updateHoveredBarImpl() will not
	/// hide a bar while that is true - hiding it would end the drag under the pointer.
	bool aVolumeSliderIsBeingDragged() const;

	/// Asks for a hover update on the next turn of the event loop instead of performing one immediately,
	/// coalescing repeats. What enterEvent(), leaveEvent() and mouseMoveEvent() use; relayout() still
	/// calls updateHoveredBar() directly, since it does not run from inside Qt's own event delivery.
	///
	/// The reason for the indirection is that those three run *inside* Qt's mouse and enter/leave
	/// dispatch, and updateHoveredBar() shows and hides real QWidgets. Changing a widget's visibility
	/// while QApplicationPrivate::dispatchEnterLeave() is part-way through walking the widgets it decided
	/// to notify means mutating the hierarchy that walk is still using - which a Kubuntu tester hit as a
	/// hard SIGSEGV inside Qt's own QWidgetPrivate::invalidateGraphicsEffectsRecursively(), reached from
	/// setVisible(false) called straight out of dispatchEnterLeave, while merely hovering the splitter
	/// between the chat log and the video panel. Deferring by one event-loop turn lets Qt finish that walk
	/// completely before any bar is shown or hidden, so nothing is mutated underneath it.
	///
	/// This is a different failure from the reentrancy m_updatingHoveredBar guards against - that one
	/// recursed thousands of frames deep into a stack overflow, this one is an immediate crash on a single
	/// pass - but both come of the same root cause: doing widget work from inside Qt's event delivery for
	/// the very events that widget work provokes. The guard stays regardless; it is the narrower fix and
	/// still covers relayout()'s own synchronous path.
	void scheduleHoveredBarUpdate();

	/// Whether scheduleHoveredBarUpdate() already has an update posted and not yet run.
	bool m_hoveredBarUpdateScheduled = false;

	/// Bumped by relayoutControls() every time it actually creates or destroys a control bar, and by
	/// clear(). What lets updateHoveredBarImpl() distinguish "the bars merely moved" from "the set of bars
	/// changed" - the first needs no work at all, the second invalidates everything it knows.
	///
	/// A counter rather than a cached pointer to the currently-shown bar, deliberately: bars are owned by
	/// unique_ptrs that deleteLater() the widget when dropped, so a remembered raw QWidget* would outlive
	/// what it points at the moment a stream ends, and calling setVisible() on it later would be a
	/// use-after-free - the very kind of bug this whole area is being hardened against.
	int m_controlsGeneration = 0;

	/// The m_controlsGeneration that m_hoveredSlot was last decided against. Unequal to the current one
	/// means the bar set has changed underneath that decision and it has to be made again.
	int m_hoveredBarGeneration = -1;

	/// See hoveredBarAppliedCountForTesting(). Incremented only on a pass that gets past the early return
	/// and actually touches widgets.
	int m_hoveredBarAppliedCount = 0;

	/// Builds and (still hidden) positions the picture-in-picture window a fullscreened tile is actually
	/// shown in - see FullscreenVideoWindow's own comment for why the grid does not simply fill itself the
	/// way an early version did. Shows, updates, or hides that window to match m_focus, called from
	/// relayout() so it can never fall out of sync with which tile paintEvent() and the control bars agree
	/// is focused.
	void updateFullscreenWindow();

	/// Tells the fullscreen window, if there is one, that the given rectangle of the focused tile's
	/// picture - in that picture's own pixel coordinates - has changed, so it repaints just that much of
	/// the monitor on its next coalesced repaint. The cheap per-tile sibling of updateFullscreenWindow(),
	/// which repaints everything and is reserved for structural changes.
	void notifyFullscreenContentChanged(const QRect &changed);
	/// Sets a sender's screen-share volume from outside its tile's slider - the fullscreen bar's.
	void setShareVolumePercent(unsigned int senderSession, int percent);

	/// The slot index (see Layout) the given surface currently occupies, or -1 if it holds no cell right
	/// now (watched but blank). What lets a tile update repaint only its own cell.
	int slotForSurface(std::uint64_t key) const;

	/// The remote surface occupying the given slot, or nullptr if the slot is empty or holds one of your
	/// own tiles. The hit-testing half of the walk paintEvent() draws with.
	const Surface *surfaceAtSlot(int slot) const;

	/// The name and, for anything other than a camera, the kind of stream a tile is showing - "Screen",
	/// "Window", "App" - shared between paintEvent()'s labels and the fullscreen window's, so the two
	/// never describe the same tile differently.
	QString labelForSurface(const Surface &surface) const;

	/// Recomputes the layout, brings every control bar and the fullscreen window in line with it, and
	/// schedules a repaint - the one place "something changed, the grid may need to look different" goes
	/// through, called from every slot and click handler that used to call update() directly, and from
	/// resizeEvent() below for a plain window resize that does not otherwise change what update() would
	/// have repainted anyway.
	void relayout();

	void paintEvent(QPaintEvent *event) override;

	void resizeEvent(QResizeEvent *event) override;

	void mouseMoveEvent(QMouseEvent *event) override;
	void enterEvent(QEnterEvent *event) override;
	void leaveEvent(QEvent *event) override;

	/// A single click on an unwatched placeholder tile starts watching it - the placeholder itself is the
	/// "click to watch" button, not just the small eyeball in its hover bar. Press and release are
	/// tracked separately so a drag that ends on a different tile does not count as a click on either.
	void mousePressEvent(QMouseEvent *event) override;
	void mouseReleaseEvent(QMouseEvent *event) override;

	/// Toggles fullscreen on whichever tile is under the cursor: focuses it if nothing is focused, returns
	/// to the grid if that same tile already is, or moves focus straight to the newly clicked one if a
	/// different tile was focused. Matches the "double-click a tile to expand it, double-click again to
	/// shrink it back" convention every other video call uses. The fullscreen button on each tile's control
	/// bar does the same thing by the more discoverable route of an actual click target.
	void mouseDoubleClickEvent(QMouseEvent *event) override;

	/// Esc leaves fullscreen, the same key every other view in this application already uses to back out
	/// of something. Does nothing when no tile is focused, rather than consuming the event, so a plain Esc
	/// still reaches whatever else might want it when the grid is not the reason it was pressed.
	void keyPressEvent(QKeyEvent *event) override;

public:
	QSize sizeHint() const override;

protected:
	/// Grows a surface so the given rectangle fits, within the bounds above. Returns false if the
	/// rectangle cannot be accommodated. A canvas is made at least @p announced big (an empty size for none),
	/// and after MAX_EXACT_CANVAS_GROWTHS enlargements, counted in @p growths, it grows in steps.
	static bool growToFit(QImage &canvas, int x, int y, int width, int height, const QSize &announced, int &growths);

	/// Tells the workers decoding a surface's queued tiles that nobody wants them, so those not started yet
	/// are skipped. For when the queue is dropped: the tiles stay alive in the workers' hands, and used to be
	/// decoded all the same.
	static void cancelPendingTiles(const Surface &surface);

	/// Turns one unit's payload into an image using the codec the stream announced. Returns a null
	/// image if the codec is unknown, unsupported, or the payload did not decode.
	static QImage decodeUnit(Surface &surface, const QByteArray &payload);

	/// The TiledImage half of decodeUnit(), pulled out on its own: unlike VP8, whose decoder carries
	/// reference-frame state that must only ever be touched from one thread in strict order, a JPEG tile
	/// is a pure function of its own bytes alone - nothing else about the surface it belongs to matters to
	/// decoding it. That statelessness is what makes it safe to run this off the GUI thread at all, which
	/// onVideoUnitReceived() does for exactly this codec. decodeUnit() itself still calls this for the
	/// synchronous TestVideoGrid-facing cases that expect one.
	static QImage decodeJpegTile(const QByteArray &payload);

	/// The continuation of onVideoUnitReceived() for a TiledImage unit, once its JPEG decode - dispatched
	/// there to a background thread, see the comment at that call site - has actually finished. Re-looks
	/// up the surface by key rather than capturing a reference to it: the decode ran asynchronously, so
	/// the surface may have been removed, or stopped being watched, in the meantime, and a stale result
	/// must be discarded rather than painted into whatever now occupies - or no longer occupies - that
	/// slot in m_surfaces.
	void onTiledImageTileDecoded(unsigned int senderSession, unsigned int streamID, unsigned int x, unsigned int y,
								 QImage tile, quint64 frameNumber);

	/// Paints one successfully decoded tile into its surface's canvas and brings the rest of the grid in
	/// line with it - shared by onVideoUnitReceived()'s own synchronous VP8 path and
	/// onTiledImageTileDecoded()'s asynchronous one, so the two never have a reason to disagree about what
	/// a successful decode actually does.
	void applyDecodedTile(std::uint64_t key, Surface &surface, unsigned int x, unsigned int y, const QImage &tile);
};

#endif // MUMBLE_MUMBLE_VIDEOGRID_H_
