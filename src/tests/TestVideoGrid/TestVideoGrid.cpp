// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

// The last hop: tiles produced by the real encoder, painted into the real display surface.
//
// Together with TestVideoPipeline this closes the loop from a captured frame to what a viewer actually
// sees, so a mistake in tile placement shows up as a wrong picture here rather than as a bug report.

#include "Mumble.pb.h"
#include "VideoEncoder.h"
#include "VideoGrid.h"
#include "VideoSource.h"
#include "VpxCodec.h"

#include <QObject>
#include <QSignalSpy>
#include <QtGui/QImage>
#include <QtGui/QImageWriter>
#include <QtGui/QPainter>
#include <QtTest>

#include <algorithm>
#include <cstdint>
#include <vector>

namespace {

constexpr unsigned int SENDER = 5;
constexpr unsigned int STREAM = 1;

/// Announces a stream, as the VideoState message does, and marks it watched. Nothing is decoded without
/// the announcement: the payload never says which codec produced it, so an unannounced stream has no
/// decoder to hand it to. A newly announced stream also starts out an unwatched preview - see
/// Surface::watching - so this additionally opts it in, matching what every test in this file other than
/// the ones about the preview state itself actually wants: units delivered right after this decode.
void announce(VideoGrid &grid, unsigned int sender, unsigned int stream,
			  int codec      = MumbleProto::VideoState_Codec_TiledImage,
			  int sourceKind = MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN) {
	grid.setStreamCodec(sender, stream, sourceKind, codec);
	grid.setWatching(sender, stream, true);
}

/// TiledImage tiles now decode on a background thread - see VideoGrid::onTiledImageTileDecoded() - so a
/// test that just called onVideoUnitReceived() for one has to pump the event loop before checking the
/// result, or it is checking a decode that has not actually happened yet. VP8 stays fully synchronous and
/// never needs this. 200ms is generous for a JPEG this small on an otherwise-idle thread pool - qWait()
/// does process events for the full duration given, not just until something happens, so this is a real
/// per-call cost, not a ceiling - but reliability against a slower or loaded machine matters more here
/// than shaving this test suite's total run time.
void waitForAsyncDecode() {
	QTest::qWait(200);
}

/// Feeds every tile of one encoded frame into the grid, as the network path would.
void deliverFrame(VideoGrid &grid, const std::vector< EncodedVideoUnit > &units, unsigned int sender,
				  unsigned int stream, int codec = MumbleProto::VideoState_Codec_TiledImage) {
	announce(grid, sender, stream, codec);


	for (const EncodedVideoUnit &unit : units) {
		grid.onVideoUnitReceived(
			sender, stream, unit.header.frameNumber, unit.header.isKeyframe, unit.header.x, unit.header.y,
			QByteArray(reinterpret_cast< const char * >(unit.payload.data()), static_cast< int >(unit.payload.size())));
	}

	if (codec == MumbleProto::VideoState_Codec_TiledImage) {
		waitForAsyncDecode();
	}
}

/// Mean absolute per-channel difference between two images of the same size, 0-255.
double meanDifference(const QImage &a, const QImage &b) {
	if (a.size() != b.size() || a.isNull()) {
		return 255.0;
	}

	const QImage left  = a.convertToFormat(QImage::Format_RGB32);
	const QImage right = b.convertToFormat(QImage::Format_RGB32);

	double total = 0.0;

	for (int y = 0; y < left.height(); ++y) {
		for (int x = 0; x < left.width(); ++x) {
			const QRgb p = left.pixel(x, y);
			const QRgb q = right.pixel(x, y);

			total += std::abs(qRed(p) - qRed(q)) + std::abs(qGreen(p) - qGreen(q)) + std::abs(qBlue(p) - qBlue(q));
		}
	}

	return total / (left.width() * left.height() * 3.0);
}

} // namespace

class TestVideoGrid : public QObject {
	Q_OBJECT
private slots:
	void backgroundTilesPaintInArrivalOrder();
	void lateNetworkTilesCannotOverwriteNewPixels();
	void resizingPreservesWatchingAndDiscardsOldPixels();
	void unwatchDiscardsPendingTiles();
	void announcementMakesTheDockVisible();
	void unsubscribeRepliesPreserveTheTileAndSubsequentWatch();
	void removingRemoteVideoKeepsLocalPreviewVisible();
	void anEncodedFrameIsReassembledIntoThePicture();
	void aPartialFrameShowsWhatArrived();
	void surfaceGrowthKeepsWhatWasAlreadyDrawn();
	void twoStreamsFromTheSameSenderCoexist();
	void aRestartedStreamOfTheSameKindReplacesTheOld();
	void reannouncingAStreamDiscardsItsOldPicture();
	void sendersAppearAndDisappear();
	void theSenderCountIsCapped();
	void tilesOutsideTheSurfaceBoundAreRefused();
	void aVp8StreamIsDecoded();
	void unitsForAnUnannouncedStreamAreDropped();
	void aWholeFrameAwayFromTheOriginIsRefused();
	void anUnknownCodecIsDropped();
	void aSenderKeepsItsNameAcrossANewStream();
	void aStuckDecoderAsksForAKeyframe();
	void aGapInVp8FramesFreezesInsteadOfCorrupting();
	void framesBeforeTheFirstKeyframeAreKeptForIt();
	void threadedDecodingPaintsTheNewestFrame();
	void bunchedFramesArePlayedOutAtTheirOwnPace();
	void threadedDecodingDropsFramesOfAStoppedStream();
	void decodeResumesAtTheNextKeyframe();
	void unwatchingReleasesThePicture();
	void anUnrecoverableGapFallsBackToAKeyframe();
	void aStaleVp8FrameArrivingLateIsDropped();
	void anAnnouncedButBlankStreamPaintsWithoutCrashing();
	void aNewStreamStartsAsAnUnwatchedPreview();
	void nonJpegDataIsRefused();
	void aTileLargerThanTheEncoderMakesIsNotDecoded();
	void aProgressiveJpegTileIsNotDecoded();
	void anAnnouncedSizeIsTheCanvasFromTheFirstTile();
	void aCanvasGrownAPixelAtATimeGrowsInSteps();
	void itPaintsWithoutCrashing();
	void rapidWatchToggleWhileFramesArriveDoesNotCrash();
	void firstFrameShowingTheDockDoesNotReenterUnsafely();
	void watchedStreamGoingSilentIsDroppedAsStale();
	void watchedStreamStillActiveIsNotDroppedAsStale();
	void routineTileUpdatesDoNotReflowEveryTilesControls();
	void tiledImageDecodeDoesNotBlockTheCallingThread();
	void stalledStreamGetsOneKeyframeRequest();
	void senderSessionsReportsEachSessionOnceWatchedOrNot();
	void hoverEventsDoNotTouchWidgetsInsideQtsOwnDispatch();
	void resizingDoesNotChurnTheHoverBarsVisibility();
	void aSingleClickOnAPlaceholderStartsWatching();
	void aSingleClickOnAWatchedTileDoesNothing();
	void aReplacedStreamWithdrawsTheOldSubscription();
	void aToggledShareResumesWatchingWithinTheGraceWindow();
	void aRestartOfADifferentKindDoesNotResume();
	void aRestartFromADepartedSenderDoesNotResume();
	void fullscreenDoesNotCopyTheCanvasOnEveryTile();
	void aPoppedOutTileLeavesTheGrid();
	void severalTilesCanBePoppedOutAtOnce();
	void aPoppedOutWindowFollowsARotatedStream();
	void fullscreenFollowsARotatedStream();
	void aReplacedStreamKeepsShowingTheOutgoingPicture();
	void aWholeFrameStreamCanChangeShapeWithoutANewStreamId();
	void hidingOtherPeoplesVideoKeepsItToPutBack();
	void doubleClickingYourOwnTileFullscreensIt();
	void yourOwnTileShowsWhoIsWatchingWithoutHovering();
	void aPoppedOutWindowCanBeDraggedByItsPicture();
	void anUntimedStreamIsHeldForTheOldFixedDelay();
	void aCleanPathSettlesToTheShallowestBuffer();
	void theBufferNeverShrinksFasterThanTheRamp();
	void framesArrivingLateDeepenTheBufferAtOnce();
	void aFasterPathThrowsAwayWhatWasMeasuredBefore();
};

namespace {
class ControlledDecodeGrid : public VideoGrid {
public:
	using VideoGrid::decodeJpegTile;
	using VideoGrid::growToFit;

	std::shared_ptr< PendingTile > queueTile(const QColor &color) {
		auto tile   = std::make_shared< PendingTile >();
		tile->image = QImage(32, 32, QImage::Format_RGB32);
		tile->image.fill(color);
		m_surfaces.at(surfaceKey(SENDER, STREAM)).pendingTiles.push_back(tile);
		return tile;
	}

	void finish(const std::shared_ptr< PendingTile > &tile) {
		tile->ready = true;
		applyReadyTiles(SENDER, STREAM);
	}
};
} // namespace

void TestVideoGrid::backgroundTilesPaintInArrivalOrder() {
	ControlledDecodeGrid grid;
	announce(grid, SENDER, STREAM);
	const auto older = grid.queueTile(Qt::red);
	const auto newer = grid.queueTile(Qt::green);
	grid.finish(newer);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());
	grid.finish(older);
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).pixelColor(0, 0), QColor(Qt::green));
}

void TestVideoGrid::unwatchDiscardsPendingTiles() {
	ControlledDecodeGrid grid;
	announce(grid, SENDER, STREAM);
	const auto old = grid.queueTile(Qt::red);
	grid.setWatching(SENDER, STREAM, false);
	// And its worker is told, so that one which has not started does not decode it for nothing.
	QVERIFY(old->superseded.load());
	grid.setWatching(SENDER, STREAM, true);
	grid.finish(old);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());
	const auto current = grid.queueTile(Qt::green);
	grid.finish(current);
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).pixelColor(0, 0), QColor(Qt::green));
}

void TestVideoGrid::announcementMakesTheDockVisible() {
	VideoGrid grid;
	grid.hide();
	connect(&grid, &VideoGrid::senderCountChanged, &grid, [&](int count) { grid.setVisible(count > 0); });
	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_Camera, MumbleProto::VideoState_Codec_VP8);
	QVERIFY(grid.isVisible());
	QCOMPARE(grid.senderCount(), 1);
}

void TestVideoGrid::unsubscribeRepliesPreserveTheTileAndSubsequentWatch() {
	VideoGrid grid;
	announce(grid, SENDER, STREAM);
	grid.setWatching(SENDER, STREAM, false);
	QVERIFY(grid.consumeUnsubscribeAcknowledgement(SENDER, STREAM));
	QCOMPARE(grid.senderCount(), 1);
	QVERIFY(!grid.consumeUnsubscribeAcknowledgement(SENDER, STREAM));

	grid.setWatching(SENDER, STREAM, true);
	grid.setWatching(SENDER, STREAM, false);
	grid.setWatching(SENDER, STREAM, true);
	QVERIFY(grid.consumeUnsubscribeAcknowledgement(SENDER, STREAM));
	QSignalSpy toggles(&grid, &VideoGrid::watchToggled);
	grid.setWatching(SENDER, STREAM, true);
	QCOMPARE(toggles.count(), 0);
	// An unsolicited withdrawal must still reach the caller's permission-revocation handling.
	QVERIFY(!grid.consumeUnsubscribeAcknowledgement(SENDER, STREAM));
}

void TestVideoGrid::removingRemoteVideoKeepsLocalPreviewVisible() {
	VideoGrid grid;
	connect(&grid, &VideoGrid::senderCountChanged, &grid, [&](int count) { grid.setVisible(count > 0); });
	QImage preview(32, 32, QImage::Format_RGB32);
	preview.fill(Qt::red);
	grid.setSelfCameraFrame(preview);
	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_Camera, MumbleProto::VideoState_Codec_VP8);
	grid.removeSender(SENDER, STREAM);
	QVERIFY(grid.isVisible());
}

void TestVideoGrid::anEncodedFrameIsReassembledIntoThePicture() {
	SyntheticVideoSource source(640, 480);
	// A smooth gradient rather than the default noise. Noise is incompressible, so JPEG mangles it and a
	// fidelity comparison would measure the codec rather than the tiling. A gradient varies across both
	// axes, so a tile drawn at the wrong offset still shows up plainly, while quantisation error stays
	// small enough for the threshold below to mean something.
	source.setChangeRatio(0);

	TiledImageEncoder encoder;

	const QImage original = source.render(0);

	VideoGrid grid;
	deliverFrame(grid, encoder.encode(original, STREAM, 1, 1), SENDER, STREAM);

	const QImage shown = grid.surfaceFor(SENDER, STREAM);

	QCOMPARE(shown.size(), original.size());

	// JPEG is lossy, so this cannot be an exact comparison. A mean difference of a level or two is normal
	// for quality 80 on smooth content; a tile placed at the wrong offset runs into the tens.
	const double difference = meanDifference(original, shown);

	QVERIFY2(difference < 4.0, qPrintable(QStringLiteral("mean difference %1").arg(difference)));

	// And prove the threshold is actually discriminating, or this test would pass whatever the grid drew.
	// Mirroring rather than moving a single tile: the gradient varies along x, so a mirror changes almost
	// every pixel, whereas displacing one 128x128 tile touches only five percent of a 640x480 frame and
	// barely moves the mean at all.
	// QImage::flipped() is Qt 6.9+; mirrored() is the same operation before that (and deprecated after).
#if QT_VERSION >= QT_VERSION_CHECK(6, 9, 0)
	const QImage mirroredShown = shown.flipped(Qt::Horizontal);
#else
	const QImage mirroredShown = shown.mirrored(true, false);
#endif
	QVERIFY(meanDifference(original, mirroredShown) > 4.0);
}

void TestVideoGrid::aPartialFrameShowsWhatArrived() {
	SyntheticVideoSource source(640, 480);
	TiledImageEncoder encoder;

	std::vector< EncodedVideoUnit > units = encoder.encode(source.render(0), STREAM, 1, 1);
	QVERIFY(units.size() > 4);

	// Drop half the tiles, as loss would. The surface must still show the ones that made it: this is the
	// property that makes independently decodable tiles worth the overhead.
	units.resize(units.size() / 2);

	VideoGrid grid;
	deliverFrame(grid, units, SENDER, STREAM);

	const QImage shown = grid.surfaceFor(SENDER, STREAM);
	QVERIFY(!shown.isNull());

	// Something was drawn, rather than the surface staying blank waiting for a complete frame.
	bool anyNonBlack = false;

	for (int y = 0; y < shown.height() && !anyNonBlack; ++y) {
		for (int x = 0; x < shown.width(); ++x) {
			if (shown.pixel(x, y) != qRgb(0, 0, 0)) {
				anyNonBlack = true;
				break;
			}
		}
	}

	QVERIFY(anyNonBlack);
}

void TestVideoGrid::surfaceGrowthKeepsWhatWasAlreadyDrawn() {
	VideoGrid grid;

	QImage first(64, 64, QImage::Format_RGB32);
	first.fill(QColor(200, 30, 40));

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(first.save(&buffer, "JPEG", 95));
	buffer.close();

	announce(grid, SENDER, STREAM);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(64, 64));

	// A tile further right and down forces the surface to grow.
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 64, 64, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(128, 128));

	// And the first tile is still there. Reallocating blank would make a resolution change flash black.
	const QRgb corner = grid.surfaceFor(SENDER, STREAM).pixel(10, 10);
	QVERIFY(qRed(corner) > 150);
	QVERIFY(qGreen(corner) < 100);
}

// Regression test for the bug this class shipped with: a second VideoState from a sender who already had
// a surface replaced it wholesale, so a camera and a screen from one person could never both be shown -
// whichever was announced second silently ate the first. Two different stream ids from one sender must
// now produce two independent surfaces, neither disturbing the other.
void TestVideoGrid::twoStreamsFromTheSameSenderCoexist() {
	VideoGrid grid;

	QImage big(128, 128, QImage::Format_RGB32);
	big.fill(Qt::white);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(big.save(&buffer, "JPEG", 90));
	buffer.close();

	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Camera);
	grid.onVideoUnitReceived(SENDER, 1, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, 1).size(), QSize(128, 128));

	QImage small(32, 32, QImage::Format_RGB32);
	small.fill(Qt::white);

	QByteArray smallEncoded;
	QBuffer smallBuffer(&smallEncoded);
	smallBuffer.open(QIODevice::WriteOnly);
	QVERIFY(small.save(&smallBuffer, "JPEG", 90));
	smallBuffer.close();

	// A second stream id from the same sender - camera plus screen, in practice. Of a different kind:
	// a second stream of the SAME kind is a restart and replaces the first (see the next test).
	announce(grid, SENDER, 2, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Display);
	grid.onVideoUnitReceived(SENDER, 2, 0, true, 0, 0, smallEncoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, 2).size(), QSize(32, 32));

	// The first stream's picture is untouched by the second one arriving.
	QCOMPARE(grid.surfaceFor(SENDER, 1).size(), QSize(128, 128));

	// Both count toward what gets drawn: this is two tiles, not one replacing the other.
	QCOMPARE(grid.senderCount(), 2);

	// Ending just the second stream leaves the first exactly as it was.
	grid.removeSender(SENDER, 2);
	QVERIFY(grid.surfaceFor(SENDER, 2).isNull());
	QCOMPARE(grid.surfaceFor(SENDER, 1).size(), QSize(128, 128));
	QCOMPARE(grid.senderCount(), 1);
}

// Re-announcing the *same* stream id with a new codec discards whatever was drawn under it: the protocol
// guarantees a stream id is reused only when nothing about its content is still valid.
void TestVideoGrid::reannouncingAStreamDiscardsItsOldPicture() {
	VideoGrid grid;

	QImage big(128, 128, QImage::Format_RGB32);
	big.fill(Qt::white);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(big.save(&buffer, "JPEG", 90));
	buffer.close();

	announce(grid, SENDER, STREAM);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(128, 128));

	// Same stream id, announced again with a different codec - a misbehaving peer, since the protocol
	// says this id should have changed, but the grid must not go on treating stale tiles as current.
	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());
}

void TestVideoGrid::sendersAppearAndDisappear() {
	VideoGrid grid;
	QSignalSpy spy(&grid, &VideoGrid::senderCountChanged);

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	announce(grid, 1, STREAM);
	announce(grid, 2, STREAM);
	// Announcements expose the watch controls before any media can arrive.
	QCOMPARE(spy.count(), 2);
	spy.clear();
	grid.onVideoUnitReceived(1, STREAM, 0, true, 0, 0, encoded);
	grid.onVideoUnitReceived(2, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), 2);
	QCOMPARE(spy.count(), 2);

	// Further tiles from a known sender are not a new arrival.
	grid.onVideoUnitReceived(1, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(spy.count(), 2);

	grid.removeSender(1);
	QCOMPARE(grid.senderCount(), 1);
	QCOMPARE(spy.count(), 3);

	// Removing someone who is not there changes nothing.
	grid.removeSender(99);
	QCOMPARE(spy.count(), 3);

	grid.clear();
	QCOMPARE(grid.senderCount(), 0);
	QCOMPARE(spy.count(), 4);
}

void TestVideoGrid::theSenderCountIsCapped() {
	VideoGrid grid;

	QImage tile(16, 16, QImage::Format_RGB32);
	tile.fill(Qt::blue);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	for (unsigned int session = 1; session <= VideoGrid::MAX_SENDERS + 10; ++session) {
		announce(grid, session, STREAM);
		grid.onVideoUnitReceived(session, STREAM, 0, true, 0, 0, encoded);
	}

	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), VideoGrid::MAX_SENDERS);
}

// The bug this file shipped: every camera stream uses VP8, the grid only ever called the JPEG decoder,
// and so a viewer saw nothing at all while packets arrived normally. Nothing here covered a codec other
// than the default, so nothing failed.
void TestVideoGrid::aVp8StreamIsDecoded() {
	// Not checking isValid() here: the encoder builds its context on the first frame, once it knows the
	// resolution, so it is legitimately invalid until then.
	VpxEncoder encoder;

	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(128, 128);
	source.setChangeRatio(100);

	const QImage frame = source.render(0);
	QVERIFY(!frame.isNull());

	const std::vector< EncodedVideoUnit > units = encoder.encode(frame, STREAM, 0, 0, true);
	QVERIFY(!units.empty());

	VideoGrid grid;
	deliverFrame(grid, units, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	QCOMPARE(grid.senderCount(), 1);
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(128, 128));
}

// x and y come off the wire. For a whole-frame codec the frame covers the surface, so the only
// legitimate value is the origin - and anything else is not merely wrong, it is expensive: the frame
// gets painted into a canvas grown to fit the claimed position, which at the surface bound is 33 MB
// held and a full-frame copy on the GUI thread for every frame of the share. One unvalidated field.
void TestVideoGrid::aWholeFrameAwayFromTheOriginIsRefused() {
	VpxEncoder encoder;
	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(128, 128);
	source.setChangeRatio(100);

	const std::vector< EncodedVideoUnit > units = encoder.encode(source.render(0), STREAM, 0, 0, true);
	QVERIFY(!units.empty());

	VideoGrid grid;
	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const QByteArray payload(reinterpret_cast< const char * >(units[0].payload.data()),
							 static_cast< int >(units[0].payload.size()));

	// The same frame the previous test decodes, claiming to belong at 1920,1080.
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 1920, 1080, payload);

	QCOMPARE(grid.senderCount(), 0);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());

	// And the surface is not left poisoned: the same stream still works once a well-formed unit arrives.
	grid.onVideoUnitReceived(SENDER, STREAM, 1, true, 0, 0, payload);

	QCOMPARE(grid.senderCount(), 1);
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(128, 128));
}

// Units must never select their own decoder: the payload comes from another client, so trusting it to
// say what it is would make every decoder in the client reachable by anyone who can send a packet.
void TestVideoGrid::unitsForAnUnannouncedStreamAreDropped() {
	VideoGrid grid;

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray jpeg;
	QBuffer buffer(&jpeg);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG"));

	// Perfectly valid JPEG, but no announcement arrived for this stream.
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, jpeg);
	QCOMPARE(grid.senderCount(), 0);

	// And it starts working the moment the announcement does arrive.
	announce(grid, SENDER, STREAM);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, jpeg);
	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), 1);
}

void TestVideoGrid::anUnknownCodecIsDropped() {
	VideoGrid grid;

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray jpeg;
	QBuffer buffer(&jpeg);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG"));

	// CODEC_UNKNOWN is what a codec added after this build resolves to. Dropped, not guessed at, even
	// though these particular bytes would decode.
	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_CODEC_UNKNOWN);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, jpeg);
	QCOMPARE(grid.senderCount(), 0);
}

// A receiver holds a surface from the announcement onward, before anything has decoded into it. If it
// is not sharing its own camera either, there is a window where a surface exists but nothing is drawable
// - and the grid still has to survive being painted in it.
// The green-frame bug: VP8 decodes an inter-frame whose reference was lost into a plausible corrupted
// image rather than failing, so the failure-counting recovery path never noticed anything was wrong.
// The grid enforces frame continuity itself: a gap freezes the picture on the last good frame and asks
// for the missing frame to be re-sent - once, not per held unit. A keyframe is the fallback, below.
void TestVideoGrid::aGapInVp8FramesFreezesInsteadOfCorrupting() {
	VpxEncoder encoder;
	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(128, 128);
	source.setChangeRatio(100);

	VideoGrid grid;
	QSignalSpy needed(&grid, &VideoGrid::keyframeNeeded);
	QSignalSpy retransmit(&grid, &VideoGrid::retransmitNeeded);

	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	// Frames 0 (keyframe), 1, 2 encoded against each other; the wire loses frame 1.
	const auto f0 = encoder.encode(source.render(0), STREAM, 0, 0, true);
	const auto f1 = encoder.encode(source.render(1), STREAM, 1, 1, false);
	const auto f2 = encoder.encode(source.render(2), STREAM, 2, 2, false);
	QVERIFY(!f0.empty() && !f1.empty() && !f2.empty());

	deliverFrame(grid, f0, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const QImage afterKeyframe = grid.surfaceFor(SENDER, STREAM);
	QVERIFY(!afterKeyframe.isNull());

	// Frame 1 has not arrived; frame 2 does. Feeding it to the decoder would "succeed" with garbage, so
	// the grid must not: the canvas stays exactly the frame-0 picture.
	deliverFrame(grid, f2, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	QCOMPARE(meanDifference(grid.surfaceFor(SENDER, STREAM), afterKeyframe), 0.0);
	QCOMPARE(needed.count(), 0);
	// Not asked for whole yet: a frame that is only partly arrived is completed by the reassembler's own
	// request for its missing fragments, so the whole frame is asked for only once the gap has lasted.
	QCOMPARE(retransmit.count(), 0);

	// Further inter-frames while frozen change nothing; once the gap is old enough, frame 1 is asked for -
	// once, not per held frame.
	// Longer than VideoGrid::VP8_WHOLE_FRAME_REQUEST_MSEC (100 ms), well short of the hold limit.
	QTest::qWait(150);
	const auto f3 = encoder.encode(source.render(3), STREAM, 3, 3, false);
	deliverFrame(grid, f3, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	QCOMPARE(meanDifference(grid.surfaceFor(SENDER, STREAM), afterKeyframe), 0.0);
	QCOMPARE(retransmit.count(), 1);
	QCOMPARE(retransmit.at(0).at(2).value< quint64 >(), quint64(1));
	QCOMPARE(needed.count(), 0);

	// The re-sent frame 1 arrives: frames 1, 2 and 3 are decoded in order, with no keyframe needed.
	deliverFrame(grid, f1, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	QVERIFY(meanDifference(grid.surfaceFor(SENDER, STREAM), afterKeyframe) > 1.0);
	QCOMPARE(needed.count(), 0);
}

// A keyframe is many fragments where an inter-frame is a few, so under loss the frames after it routinely
// complete first while it is still being retransmitted. They must wait for it, not be thrown away: the
// reassembler never rebuilds a unit it has already completed, so a discarded frame is gone for good.
void TestVideoGrid::framesBeforeTheFirstKeyframeAreKeptForIt() {
	VpxEncoder encoder;
	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(128, 128);
	source.setChangeRatio(100);

	VideoGrid grid;
	QSignalSpy needed(&grid, &VideoGrid::keyframeNeeded);

	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const auto f0 = encoder.encode(source.render(0), STREAM, 0, 0, true);
	const auto f1 = encoder.encode(source.render(1), STREAM, 1, 1, false);
	const auto f2 = encoder.encode(source.render(2), STREAM, 2, 2, false);
	QVERIFY(!f0.empty() && !f1.empty() && !f2.empty());

	// Frames 1 and 2 first: nothing to show yet.
	deliverFrame(grid, f1, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);
	deliverFrame(grid, f2, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	// The keyframe completes last; frames 1 and 2 are then decoded after it, so the picture is frame 2's.
	deliverFrame(grid, f0, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	VpxDecoder reference;
	reference.decode(f0[0].payload);
	reference.decode(f1[0].payload);
	const QImage expected = reference.decode(f2[0].payload);
	QVERIFY(!expected.isNull());

	QVERIFY(meanDifference(grid.surfaceFor(SENDER, STREAM), expected) < 1.0);
	QCOMPARE(needed.count(), 0);
}

// Threaded decoding: frames are decoded on the decode thread in order and painted when they come back; a
// burst delivered faster than the thread decodes ends on the last frame's picture.
void TestVideoGrid::threadedDecodingPaintsTheNewestFrame() {
	VpxEncoder encoder;
	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(320, 240);
	source.setChangeRatio(100);

	VideoGrid grid;
	grid.setThreadedDecoding(true);

	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	VpxDecoder reference;
	QImage expected;
	for (int i = 0; i < 20; ++i) {
		const auto units = encoder.encode(source.render(static_cast< std::uint64_t >(i)), STREAM, static_cast< std::uint64_t >(i),
										  static_cast< std::uint64_t >(i), i == 0);
		QVERIFY(!units.empty());
		expected = reference.decode(units[0].payload);
		deliverFrame(grid, units, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);
	}
	QVERIFY(!expected.isNull());

	QTRY_VERIFY_WITH_TIMEOUT(meanDifference(grid.surfaceFor(SENDER, STREAM), expected) < 1.0, 5000);
}

// Frames captured 33 ms apart that arrive all at once - as they do right after a lost one is re-sent - are
// shown at the pace they were captured, not all in the same instant.
void TestVideoGrid::bunchedFramesArePlayedOutAtTheirOwnPace() {
	VpxEncoder encoder;
	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(320, 240);
	source.setChangeRatio(100);

	VideoGrid grid;
	grid.setThreadedDecoding(true);
	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	VpxDecoder reference;
	QImage last;
	std::vector< std::vector< EncodedVideoUnit > > frames;
	for (int i = 0; i < 10; ++i) {
		frames.push_back(encoder.encode(source.render(static_cast< std::uint64_t >(i)), STREAM, static_cast< std::uint64_t >(i),
										static_cast< std::uint64_t >(i) * 33333 + 1000000, i == 0));
		QVERIFY(!frames.back().empty());
		last = reference.decode(frames.back()[0].payload);
	}

	for (const auto &units : frames) {
		for (const EncodedVideoUnit &unit : units) {
			grid.onVideoUnitReceived(SENDER, STREAM, unit.header.frameNumber, unit.header.isKeyframe, unit.header.x,
									 unit.header.y,
									 QByteArray(reinterpret_cast< const char * >(unit.payload.data()),
												static_cast< int >(unit.payload.size())),
									 unit.header.captureTimestampUsec);
		}
	}

	// Something is shown promptly, but not yet the last frame: that one is due a playout delay later.
	QTRY_VERIFY_WITH_TIMEOUT(!grid.surfaceFor(SENDER, STREAM).isNull(), 2000);
	QVERIFY(meanDifference(grid.surfaceFor(SENDER, STREAM), last) > 1.0);

	// And then it is.
	QTRY_VERIFY_WITH_TIMEOUT(meanDifference(grid.surfaceFor(SENDER, STREAM), last) < 1.0, 2000);
}

void TestVideoGrid::threadedDecodingDropsFramesOfAStoppedStream() {
	VpxEncoder encoder;
	encoder.setBitrate(600);

	SyntheticVideoSource source(320, 240);
	source.setChangeRatio(100);

	VideoGrid grid;
	grid.setThreadedDecoding(true);

	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const auto key = encoder.encode(source.render(0), STREAM, 0, 0, true);
	deliverFrame(grid, key, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	// Stopped watching before the decode thread is done with the frame: nothing of it is painted.
	grid.setWatching(SENDER, STREAM, false);
	QTest::qWait(300);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());
}

void TestVideoGrid::decodeResumesAtTheNextKeyframe() {
	VpxEncoder encoder;
	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(128, 128);
	source.setChangeRatio(100);

	VideoGrid grid;
	QSignalSpy needed(&grid, &VideoGrid::keyframeNeeded);

	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const auto f0 = encoder.encode(source.render(0), STREAM, 0, 0, true);
	encoder.encode(source.render(1), STREAM, 1, 1, false); // lost on the wire
	const auto f2 = encoder.encode(source.render(2), STREAM, 2, 2, false);
	const auto f3 = encoder.encode(source.render(3), STREAM, 3, 3, true); // a keyframe

	deliverFrame(grid, f0, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);
	deliverFrame(grid, f2, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const QImage frozen = grid.surfaceFor(SENDER, STREAM);

	// A keyframe needs no predecessor: it unfreezes the stream whether or not frame 1 ever turns up.
	deliverFrame(grid, f3, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	QVERIFY(meanDifference(grid.surfaceFor(SENDER, STREAM), frozen) > 1.0);
	QCOMPARE(needed.count(), 0);
}

// An unwatched tile is a placeholder, so its decoded picture is freed rather than pinned for as long as the
// sender stays; watching again starts over from the sender's next keyframe.
void TestVideoGrid::unwatchingReleasesThePicture() {
	VpxEncoder encoder;
	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(128, 128);
	source.setChangeRatio(100);

	VideoGrid grid;
	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	deliverFrame(grid, encoder.encode(source.render(0), STREAM, 0, 0, true), SENDER, STREAM,
				 MumbleProto::VideoState_Codec_VP8);
	QVERIFY(!grid.surfaceFor(SENDER, STREAM).isNull());

	grid.setWatching(SENDER, STREAM, false);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());

	// Watching again keeps the tile in its cell with a black picture of the same size until a frame decodes.
	grid.setWatching(SENDER, STREAM, true);
	const QImage black = grid.surfaceFor(SENDER, STREAM);
	QCOMPARE(black.size(), QSize(128, 128));
	QCOMPARE(black.pixelColor(64, 64), QColor(Qt::black));
	QCOMPARE(grid.senderCount(), 1);

	// Not a keyframe: the decoder that held its reference is gone, so this cannot be decoded.
	deliverFrame(grid, encoder.encode(source.render(1), STREAM, 1, 1, false), SENDER, STREAM,
				 MumbleProto::VideoState_Codec_VP8);
	QCOMPARE(grid.surfaceFor(SENDER, STREAM), black);

	deliverFrame(grid, encoder.encode(source.render(2), STREAM, 2, 2, true), SENDER, STREAM,
				 MumbleProto::VideoState_Codec_VP8);
	QVERIFY(meanDifference(grid.surfaceFor(SENDER, STREAM), black) > 1.0);
}

// When the missing frame does not come back in time, the old recovery takes over: one keyframe request,
// and the picture stays frozen (not corrupted) until it is answered.
void TestVideoGrid::anUnrecoverableGapFallsBackToAKeyframe() {
	VpxEncoder encoder;
	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(128, 128);
	source.setChangeRatio(100);

	VideoGrid grid;
	QSignalSpy needed(&grid, &VideoGrid::keyframeNeeded);

	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const auto f0 = encoder.encode(source.render(0), STREAM, 0, 0, true);
	encoder.encode(source.render(1), STREAM, 1, 1, false); // lost for good
	const auto f2 = encoder.encode(source.render(2), STREAM, 2, 2, false);
	const auto f3 = encoder.encode(source.render(3), STREAM, 3, 3, false);

	deliverFrame(grid, f0, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);
	const QImage frozen = grid.surfaceFor(SENDER, STREAM);

	deliverFrame(grid, f2, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);
	QCOMPARE(needed.count(), 0);

	QTest::qWait(800); // past VideoGrid::VP8_HOLD_MSEC
	deliverFrame(grid, f3, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	QCOMPARE(needed.count(), 1);
	QCOMPARE(meanDifference(grid.surfaceFor(SENDER, STREAM), frozen), 0.0);
}

// The reassembler delivers units in completion order, not frame order: a fragment of frame N can finish
// reassembling long after frame N+1 played. Decoding the latecomer would rewind the decoder's reference
// state and corrupt everything after it, so stale frames are dropped before the decoder sees them.
void TestVideoGrid::aStaleVp8FrameArrivingLateIsDropped() {
	VpxEncoder encoder;
	encoder.setBitrate(600);
	encoder.setFramerate(30);

	SyntheticVideoSource source(128, 128);
	source.setChangeRatio(100);

	VideoGrid grid;
	QSignalSpy needed(&grid, &VideoGrid::keyframeNeeded);

	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const auto f0 = encoder.encode(source.render(0), STREAM, 0, 0, true);
	const auto f1 = encoder.encode(source.render(1), STREAM, 1, 1, false);
	const auto f2 = encoder.encode(source.render(2), STREAM, 2, 2, false);

	deliverFrame(grid, f0, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);
	deliverFrame(grid, f1, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);
	deliverFrame(grid, f2, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const QImage current = grid.surfaceFor(SENDER, STREAM);

	// Frame 1 shows up again, late. The canvas must not move and the decoder must not be poisoned:
	// no freeze, no keyframe request, nothing.
	deliverFrame(grid, f1, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	QCOMPARE(meanDifference(grid.surfaceFor(SENDER, STREAM), current), 0.0);
	QCOMPARE(needed.count(), 0);
}

void TestVideoGrid::anAnnouncedButBlankStreamPaintsWithoutCrashing() {
	VideoGrid grid;
	grid.resize(320, 240);

	// The raw announcement, not the announce() helper: this test wants the real just-announced state,
	// still an unwatched preview, not the helper's "and mark it watched" convenience for every other test
	// in this file.
	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
						MumbleProto::VideoState_Codec_TiledImage);

	// Unwatched from the moment it is announced, so it already occupies a cell as a preview placeholder -
	// it does not wait on a canvas that, unwatched, will never fill.
	QCOMPARE(grid.senderCount(), 1);

	QImage target(320, 240, QImage::Format_RGB32);
	grid.render(&target);

	// Watching it before any tile has actually arrived is the other blank case worth covering: genuinely
	// nothing decoded yet, not a placeholder by choice. This must not divide by a zero-tile layout either.
	grid.setWatching(SENDER, STREAM, true);
	QCOMPARE(grid.senderCount(), 0);

	grid.render(&target);
}

// The eyeball-preview feature itself: a stream nobody has opted into watching yet must not be decoded -
// the whole point is to not pay for a picture nobody asked to see - but must still show something, or a
// screen full of people sharing would look like nothing was happening at all.
void TestVideoGrid::aNewStreamStartsAsAnUnwatchedPreview() {
	VideoGrid grid;

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	// Announced directly, not through the announce() helper, since the helper's whole job is to opt every
	// other test in this file out of exactly the state this one exists to check.
	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
						MumbleProto::VideoState_Codec_TiledImage);

	// Claims its cell immediately, as a preview - but nothing is decoded into it.
	QCOMPARE(grid.senderCount(), 1);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());

	// A tile arriving before anyone opted in is dropped, not queued - see onVideoUnitReceived().
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());

	// Clicking the eyeball (setWatching) is what actually starts decoding.
	grid.setWatching(SENDER, STREAM, true);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(32, 32));

	// Un-watching again keeps the tile, as a placeholder, but frees the picture behind it: paintEvent()
	// never paints it while unwatched, and watching again starts from fresh tiles anyway.
	grid.setWatching(SENDER, STREAM, false);
	QCOMPARE(grid.senderCount(), 1);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());
}

// Every tile except your own went unlabelled, because the paint code had a name for the self view and
// an empty string for everyone else.
void TestVideoGrid::aSenderKeepsItsNameAcrossANewStream() {
	VideoGrid grid;

	// No surface yet, so there is nothing to name.
	grid.setSenderName(SENDER, QStringLiteral("alice"));
	QCOMPARE(grid.senderName(SENDER), QString());

	announce(grid, SENDER, STREAM);
	grid.setSenderName(SENDER, QStringLiteral("alice"));
	QCOMPARE(grid.senderName(SENDER), QStringLiteral("alice"));

	// A second stream from the same sender - the name belongs to the person, not to any one stream.
	announce(grid, SENDER, STREAM + 1);
	QCOMPARE(grid.senderName(SENDER), QStringLiteral("alice"));

	grid.setSenderName(SENDER, QStringLiteral("alice-renamed"));
	QCOMPARE(grid.senderName(SENDER), QStringLiteral("alice-renamed"));

	grid.removeSender(SENDER);
	QCOMPARE(grid.senderName(SENDER), QString());
}

// After lost reference frames a VP8 decoder fails on every unit until a keyframe arrives, so a run of
// failures is the signal that waiting is pointless. The grid reports it; sending the actual request is
// its owner's job, since the grid has no connection.
void TestVideoGrid::aStuckDecoderAsksForAKeyframe() {
	VideoGrid grid;
	QSignalSpy needed(&grid, &VideoGrid::keyframeNeeded);

	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	const QByteArray garbage("no decoder will make sense of this");

	for (int i = 0; i < VideoGrid::KEYFRAME_REQUEST_AFTER_FAILURES - 1; ++i) {
		grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, garbage);
	}

	QCOMPARE(needed.count(), 0);

	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, garbage);
	QCOMPARE(needed.count(), 1);
	QCOMPARE(needed.at(0).at(0).toUInt(), SENDER);
	QCOMPARE(needed.at(0).at(1).toUInt(), STREAM);

	// The counter restarts after each report, so a sender that never answers is asked again only after
	// another full run - not on every subsequent unit.
	for (int i = 0; i < VideoGrid::KEYFRAME_REQUEST_AFTER_FAILURES - 1; ++i) {
		grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, garbage);
	}

	QCOMPARE(needed.count(), 1);

	// A stream announced with a codec this build cannot decode must never generate requests: they would
	// ask for something no keyframe can fix.
	VideoGrid unknowing;
	QSignalSpy futile(&unknowing, &VideoGrid::keyframeNeeded);

	announce(unknowing, SENDER, STREAM, MumbleProto::VideoState_Codec_CODEC_UNKNOWN);

	for (int i = 0; i < 3 * VideoGrid::KEYFRAME_REQUEST_AFTER_FAILURES; ++i) {
		unknowing.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, garbage);
	}

	QCOMPARE(futile.count(), 0);
}

void TestVideoGrid::tilesOutsideTheSurfaceBoundAreRefused() {
	VideoGrid grid;

	QImage tile(16, 16, QImage::Format_RGB32);
	tile.fill(Qt::red);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	// The offset comes off the network. A tile claiming to belong far outside any real frame must not
	// make the client allocate a surface to match. growToFit()'s bounds check now runs inside the
	// asynchronous continuation (see onTiledImageTileDecoded()), not inline here - waitForAsyncDecode()
	// is what makes this test actually exercise that check, rather than merely observing that nothing has
	// happened yet because the decode has not run at all.
	announce(grid, SENDER, STREAM);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 100000, 100000, encoded);
	waitForAsyncDecode();

	QCOMPARE(grid.senderCount(), 0);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());

	// Exactly at the boundary is still refused, since the tile would extend past it.
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, static_cast< unsigned int >(VideoGrid::MAX_SURFACE_WIDTH), 0,
							 encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), 0);
}

// The size a JPEG declares is read from its header, and a tile bigger than the encoder ever makes is refused
// there, before anything is decoded. It used to be anything up to a whole screen.
void TestVideoGrid::aTileLargerThanTheEncoderMakesIsNotDecoded() {
	const auto jpeg = [](int width, int height) {
		QImage image(width, height, QImage::Format_RGB32);
		image.fill(Qt::red);

		QByteArray encoded;
		QBuffer buffer(&encoded);
		buffer.open(QIODevice::WriteOnly);
		image.save(&buffer, "JPEG", 50);

		return encoded;
	};

	const QImage largest = ControlledDecodeGrid::decodeJpegTile(jpeg(TiledImageEncoder::MAX_TILE_SIZE, 16));
	QCOMPARE(largest.size(), QSize(TiledImageEncoder::MAX_TILE_SIZE, 16));

	QVERIFY(ControlledDecodeGrid::decodeJpegTile(jpeg(TiledImageEncoder::MAX_TILE_SIZE + 8, 16)).isNull());
	QVERIFY(ControlledDecodeGrid::decodeJpegTile(jpeg(16, TiledImageEncoder::MAX_TILE_SIZE + 8)).isNull());
	QVERIFY(ControlledDecodeGrid::decodeJpegTile(jpeg(VideoGrid::MAX_SURFACE_WIDTH, 16)).isNull());
}

// A progressive JPEG is decoded in a pass over the whole picture for each of its scans, and the encoder writes
// only sequential ones.
void TestVideoGrid::aProgressiveJpegTileIsNotDecoded() {
	QImage image(64, 64, QImage::Format_RGB32);
	image.fill(QColor(30, 200, 40));

	const auto encode = [&image](bool progressive) {
		QByteArray encoded;
		QBuffer buffer(&encoded);
		buffer.open(QIODevice::WriteOnly);

		QImageWriter writer(&buffer, "jpeg");
		writer.setQuality(80);
		writer.setProgressiveScanWrite(progressive);
		writer.write(image);

		return encoded;
	};

	const QByteArray progressive = encode(true);

	// SOF2, a progressive frame header. Without it this would prove nothing.
	if (!progressive.contains(QByteArray("\xFF\xC2", 2))) {
		QSKIP("this Qt's JPEG writer does not write progressive JPEG");
	}

	QVERIFY(!ControlledDecodeGrid::decodeJpegTile(encode(false)).isNull());
	QVERIFY(ControlledDecodeGrid::decodeJpegTile(progressive).isNull());
}

// A sender of this software announces its picture's size, and the canvas is made that size at the first tile,
// rather than enlarged - and copied - again for each row and column of tiles after it.
void TestVideoGrid::anAnnouncedSizeIsTheCanvasFromTheFirstTile() {
	VideoGrid grid;
	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_Display,
						MumbleProto::VideoState_Codec_TiledImage, 640, 480);
	grid.setWatching(SENDER, STREAM, true);

	QImage tile(64, 64, QImage::Format_RGB32);
	tile.fill(QColor(200, 30, 40));

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 95));
	buffer.close();

	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(640, 480));

	// The far corner fits as it is.
	grid.onVideoUnitReceived(SENDER, STREAM, 1, true, 576, 416, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(640, 480));
	QVERIFY(qRed(grid.surfaceFor(SENDER, STREAM).pixel(600, 440)) > 150);
}

// Each tile a pixel further down than the last, with nothing announced: every one of them enlarged the canvas,
// a copy of the whole of it each time, 2145 copies of a picture growing to a screen's height.
void TestVideoGrid::aCanvasGrownAPixelAtATimeGrowsInSteps() {
	QImage canvas;
	int growths = 0;

	for (int y = 0; y + 16 <= VideoGrid::MAX_SURFACE_HEIGHT; ++y) {
		QVERIFY(ControlledDecodeGrid::growToFit(canvas, 0, y, 16, 16, QSize(), growths));
	}

	QCOMPARE(canvas.size(), QSize(16, VideoGrid::MAX_SURFACE_HEIGHT));

	const int bound =
		VideoGrid::MAX_EXACT_CANVAS_GROWTHS + VideoGrid::MAX_SURFACE_HEIGHT / VideoGrid::CANVAS_GROWTH_STEP + 1;
	QVERIFY2(growths <= bound, qPrintable(QStringLiteral("%1 enlargements").arg(growths)));

	// The first few are still exact: a tile just past the canvas makes it just big enough.
	QImage exact;
	int few = 0;
	QVERIFY(ControlledDecodeGrid::growToFit(exact, 0, 0, 64, 64, QSize(), few));
	QVERIFY(ControlledDecodeGrid::growToFit(exact, 64, 64, 64, 64, QSize(), few));
	QCOMPARE(exact.size(), QSize(128, 128));
}

void TestVideoGrid::nonJpegDataIsRefused() {
	VideoGrid grid;

	// waitForAsyncDecode() after each call is what makes this test actually exercise the decode-failure
	// path asynchronously, rather than merely observing that the (now backgrounded) decode has not
	// finished yet.
	announce(grid, SENDER, STREAM);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, QByteArray("not an image at all"));
	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), 0);

	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, QByteArray());
	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), 0);

	// A PNG is a valid image but not what the codec says it is. Decoding is pinned to JPEG so that a
	// sender cannot choose which of Qt's decoders to hand its bytes to.
	QImage png(16, 16, QImage::Format_RGB32);
	png.fill(Qt::yellow);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(png.save(&buffer, "PNG"));
	buffer.close();

	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), 0);
}

void TestVideoGrid::itPaintsWithoutCrashing() {
	SyntheticVideoSource source(320, 240);
	TiledImageEncoder encoder;

	VideoGrid grid;
	grid.resize(800, 600);

	for (unsigned int sender = 1; sender <= 5; ++sender) {
		deliverFrame(grid, encoder.encode(source.render(sender), STREAM, sender, 1), sender, STREAM);
		encoder.reset();
	}

	QCOMPARE(grid.senderCount(), 5);

	// Render into an image rather than showing a window, so this works on a headless machine.
	QImage target(800, 600, QImage::Format_RGB32);
	grid.render(&target);

	// The grid drew something other than its background.
	bool anyNonBlack = false;

	for (int y = 0; y < target.height() && !anyNonBlack; y += 4) {
		for (int x = 0; x < target.width(); x += 4) {
			if (target.pixel(x, y) != qRgb(0, 0, 0)) {
				anyNonBlack = true;
				break;
			}
		}
	}

	QVERIFY(anyNonBlack);
}

// Regression test for a crash confirmed under real interactive use (not just an idle launch, which is all
// any earlier testing in this area had ever done): clicking a tile's watch button while frames were
// actively arriving crashed the client. Root cause was relayout() being reentered synchronously from
// several different directions - see VideoGrid.h's m_relayoutInProgress - while relayoutControls() was
// still creating or destroying real QWidgets. This drives the same kind of interleaving directly: toggling
// watch, delivering frames, and resizing the widget, all tightly interleaved rather than one at a time, on
// several senders at once. Reaching the end at all is most of what this test is for - a genuine reentrancy
// bug here crashes the whole test binary rather than failing a single QCOMPARE.
void TestVideoGrid::rapidWatchToggleWhileFramesArriveDoesNotCrash() {
	SyntheticVideoSource source(64, 64);
	TiledImageEncoder encoder;

	VideoGrid grid;
	grid.resize(800, 600);

	constexpr unsigned int SENDERS = 6;

	for (unsigned int sender = 1; sender <= SENDERS; ++sender) {
		grid.setStreamCodec(sender, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
							MumbleProto::VideoState_Codec_TiledImage);
	}

	// Every stream starts as an unwatched preview - see Surface::watching - which is exactly the state a
	// real call is in the instant everyone has joined: several placeholders, nothing decoding yet, all
	// waiting on someone to click their eyeball.
	QCOMPARE(grid.senderCount(), static_cast< int >(SENDERS));

	for (int round = 0; round < 60; ++round) {
		const unsigned int sender = (static_cast< unsigned int >(round) % SENDERS) + 1;

		// The click: toggling watch is exactly what the real watch button's clicked() handler does -
		// setWatching() is the one place that logic lives, whether it is reached by a click or, as here,
		// directly.
		grid.setWatching(sender, STREAM, true);

		// The frame: arriving in the same instant a real one plausibly could, right as watching flips on -
		// this is what flips a surface's canvas from blank to something real, and is what emits
		// senderCountChanged() the first time.
		auto units = encoder.encode(source.render(sender), STREAM, 1, 1);

		for (const EncodedVideoUnit &unit : units) {
			grid.onVideoUnitReceived(sender, STREAM, unit.header.frameNumber, unit.header.isKeyframe, unit.header.x,
									 unit.header.y,
									 QByteArray(reinterpret_cast< const char * >(unit.payload.data()),
												static_cast< int >(unit.payload.size())));
		}

		encoder.reset();

		// The resize: what a video dock becoming visible for the first time, a splitter drag, or a plain
		// window resize does mid-call - each one synchronously re-enters relayout() by way of
		// resizeEvent().
		grid.resize(700 + (round % 5) * 40, 500 + (round % 3) * 30);

		// And toggling back off - the other half of "somebody keeps clicking the eyeball on and off".
		grid.setWatching(sender, STREAM, false);
	}

	QImage target(800, 600, QImage::Format_RGB32);
	grid.render(&target);
}

// Forces the specific reentrancy m_relayoutInProgress guards against - a resize, triggered from inside a
// senderCountChanged connection, synchronously reentering resizeEvent() -> relayout() before
// onVideoUnitReceived() has returned to run its own trailing relayout() call - directly and
// deterministically, standing in for what a real MainWindow's video dock does the moment it is shown for
// the first time. Written to actually prove the guard matters, not just assert it exists: tried against a
// build with m_relayoutInProgress temporarily disabled, twice - once through a real QDockWidget, then in
// this more direct form after the offscreen QPA platform this suite runs under turned out not to deliver a
// real synchronous resize through QDockWidget::setVisible() the way an on-screen window does. Neither
// version crashed or failed without the guard, even though the reentrant relayoutControls() call
// unmistakably ran (confirmable by a breakpoint, not by anything this test asserts). Left in specifically
// because of that, not despite it: it is honest coverage of the mechanism the guard targets, not proof the
// guard is what the reported crash needed - see the commit message for what is and is not established.
void TestVideoGrid::firstFrameShowingTheDockDoesNotReenterUnsafely() {
	VideoGrid grid;
	grid.resize(400, 300);

	bool sawReentrantResize = false;

	QObject::connect(&grid, &VideoGrid::senderCountChanged, &grid, [&](int count) {
		if (count > 0 && !sawReentrantResize) {
			sawReentrantResize = true;

			// Standing in for MainWindow's video dock becoming visible for the first time - a resize this
			// deep inside onVideoUnitReceived() is exactly the reentrant resizeEvent() -> relayout() call
			// the mechanism above describes, happening for real rather than being merely plausible.
			grid.resize(800, 600);
		}
	});

	SyntheticVideoSource source(64, 64);
	TiledImageEncoder encoder;

	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
						MumbleProto::VideoState_Codec_TiledImage);
	grid.setWatching(SENDER, STREAM, true);

	// The first frame after watching starts is exactly what flips a surface's canvas from blank to
	// something real inside onVideoUnitReceived() - which is what emits senderCountChanged() - which, by
	// way of the handler above, resizes this same widget synchronously, from inside this same call.
	auto units = encoder.encode(source.render(1), STREAM, 1, 1);

	for (const EncodedVideoUnit &unit : units) {
		grid.onVideoUnitReceived(
			SENDER, STREAM, unit.header.frameNumber, unit.header.isKeyframe, unit.header.x, unit.header.y,
			QByteArray(reinterpret_cast< const char * >(unit.payload.data()), static_cast< int >(unit.payload.size())));
	}

	waitForAsyncDecode();

	QVERIFY(sawReentrantResize);
	QVERIFY(!grid.surfaceFor(SENDER, STREAM).isNull());
}

// Regression test for a real report: when someone's client crashed mid-share, their frozen last frame
// stayed on every remaining viewer's screen indefinitely - not merely for a few seconds, but never
// clearing on its own. msgUserRemove already exists to clean up a departed sender's video (added before
// this session, confirmed present and correct), but it depends entirely on the server actually noticing
// the disconnect and relaying that notice - and a crash that leaves the process in a non-terminating
// state (still writing a crash dump, say) can leave that noticing undone indefinitely, with nothing
// downstream able to help. This exercises the watchdog that exists for exactly that case: judging
// staleness from silence on the stream itself, needing no notification at all.
void TestVideoGrid::watchedStreamGoingSilentIsDroppedAsStale() {
	VideoGrid grid;

	// Comfortably above waitForAsyncDecode()'s own 200ms: the staleness clock starts ticking the instant
	// onVideoUnitReceived() is called, not once its (now asynchronous) decode actually finishes, so that
	// wait already eats into this budget before the "still there" check below even runs.
	grid.setStaleStreamTimeoutMsecForTesting(350);

	QSignalSpy staleSpy(&grid, &VideoGrid::streamWentStale);

	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
						MumbleProto::VideoState_Codec_TiledImage);
	grid.setWatching(SENDER, STREAM, true);

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QVERIFY(!grid.surfaceFor(SENDER, STREAM).isNull());

	// Real silence, past the (shrunk, for this test) timeout - the actual timer firing is what drops it,
	// not a direct call to the check it drives.
	QTest::qWait(500);

	QCOMPARE(staleSpy.count(), 1);
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());
}

// The other half of the same property: a stream that keeps producing units, even slowly, must never be
// mistaken for a dead one just because some real wall-clock time has passed in total.
void TestVideoGrid::watchedStreamStillActiveIsNotDroppedAsStale() {
	VideoGrid grid;
	grid.setStaleStreamTimeoutMsecForTesting(300);

	QSignalSpy staleSpy(&grid, &VideoGrid::streamWentStale);

	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
						MumbleProto::VideoState_Codec_TiledImage);
	grid.setWatching(SENDER, STREAM, true);

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	// Each gap alone stays comfortably under the timeout, even though the total elapsed time by the end
	// exceeds it several times over - what matters is the gap since the last unit, not the running total.
	for (int i = 0; i < 5; ++i) {
		grid.onVideoUnitReceived(SENDER, STREAM, static_cast< quint64 >(i), true, 0, 0, encoded);
		QTest::qWait(100);
	}

	QCOMPARE(staleSpy.count(), 0);
	QVERIFY(!grid.surfaceFor(SENDER, STREAM).isNull());
}

// Regression test for a real report: viewers watching an active screen share or camera - never the person
// sharing, whose own preview never goes through this path at all - saw real, sustained lag.
// onVideoUnitReceived() used to call the full relayout() on every single incoming unit, and
// relayoutControls() - the expensive part of that - does real per-tile widget work for every tile in the
// grid, not just the one that changed. This proves a routine tile update, within a surface that already
// has a picture, no longer pays that cost.
void TestVideoGrid::routineTileUpdatesDoNotReflowEveryTilesControls() {
	SyntheticVideoSource source(640, 480);
	source.setChangeRatio(100);

	TiledImageEncoder encoderA;
	TiledImageEncoder encoderB;

	VideoGrid grid;
	grid.resize(800, 600);

	// A second, unrelated sender in the grid too - relayoutControls(), if it ran, would touch this one's
	// control bar as well, exactly the wasted work being tested against.
	grid.setStreamCodec(2, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
						MumbleProto::VideoState_Codec_TiledImage);
	grid.setWatching(2, STREAM, true);

	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
						MumbleProto::VideoState_Codec_TiledImage);
	grid.setWatching(SENDER, STREAM, true);

	const auto deliver = [&](unsigned int sender, TiledImageEncoder &encoder, quint64 frameNumber) {
		const std::vector< EncodedVideoUnit > units =
			encoder.encode(source.render(frameNumber), STREAM, frameNumber, frameNumber);

		for (const EncodedVideoUnit &unit : units) {
			grid.onVideoUnitReceived(sender, STREAM, unit.header.frameNumber, unit.header.isKeyframe, unit.header.x,
									 unit.header.y,
									 QByteArray(reinterpret_cast< const char * >(unit.payload.data()),
												static_cast< int >(unit.payload.size())));
		}

		waitForAsyncDecode();
	};

	// The first frame for each surface is the wasBlank transition - the one case that legitimately still
	// needs the full relayout(), since it is what makes the tile occupy a cell at all.
	deliver(2, encoderB, 0);
	deliver(SENDER, encoderA, 0);

	const int countAfterFirstFrames = grid.relayoutControlsCallCountForTesting();
	QVERIFY(countAfterFirstFrames > 0);

	// Many more frames of ordinary content change, on an already-populated surface - the case this fix is
	// actually about.
	for (quint64 i = 1; i <= 20; ++i) {
		deliver(SENDER, encoderA, i);
	}

	QCOMPARE(grid.relayoutControlsCallCountForTesting(), countAfterFirstFrames);
}

// Regression test for the same lag report the previous test covers, from the other end of the fix:
// JPEG decode for TiledImage units - the busiest source of units this class ever handles - now runs on a
// background thread rather than inline, so the real, measurable decode work no longer competes with the
// GUI thread's own paint and input handling. Proven independently via a temporary qWarning() printing
// QThread::currentThread() from inside decodeJpegTile() during manual verification - every decode ran on
// a distinct worker-pool thread, never once on the app's own thread - but that instrumentation does not
// belong in shipped code, so this test instead asserts the same fact by its one directly observable
// consequence: onVideoUnitReceived() must return before the decode it just dispatched has necessarily
// finished, which a synchronous implementation could never do.
void TestVideoGrid::tiledImageDecodeDoesNotBlockTheCallingThread() {
	SyntheticVideoSource source(64, 64);
	TiledImageEncoder encoder;

	VideoGrid grid;

	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
						MumbleProto::VideoState_Codec_TiledImage);
	grid.setWatching(SENDER, STREAM, true);

	const std::vector< EncodedVideoUnit > units = encoder.encode(source.render(0), STREAM, 1, 1);
	QVERIFY(!units.empty());

	for (const EncodedVideoUnit &unit : units) {
		grid.onVideoUnitReceived(
			SENDER, STREAM, unit.header.frameNumber, unit.header.isKeyframe, unit.header.x, unit.header.y,
			QByteArray(reinterpret_cast< const char * >(unit.payload.data()), static_cast< int >(unit.payload.size())));
	}

	// Every one of those calls has already returned, but nothing has actually been painted into the
	// surface yet: the decode they dispatched has not necessarily run, because it was handed to a
	// background thread rather than done inline. QFutureWatcher::finished() cannot fire until this
	// thread's own event loop actually turns - not yet, on the very next line after dispatching it - so a
	// still-null surface here is not a timing fluke, it is the one thing a synchronous implementation
	// could never produce.
	QVERIFY(grid.surfaceFor(SENDER, STREAM).isNull());

	waitForAsyncDecode();

	QVERIFY(!grid.surfaceFor(SENDER, STREAM).isNull());
}

// TiledImage has no proactive recovery signal of its own the way VP8's frame-continuity tracking does -
// before this, a watched stream that stalled anywhere short of the full stale-drop window (see
// watchedStreamGoingSilentIsDroppedAsStale) just sat there until the periodic refresh cycle eventually
// got around to it, which for a large grid can be the whole multi-second cycle. This proves a stall past
// the (shrunk, for this test) stall threshold gets exactly one keyframeNeeded() request - not zero, and
// not a flood of them for the same silence - while staying well short of the (deliberately lengthened,
// here) drop threshold, so the surface is still there afterward.
void TestVideoGrid::stalledStreamGetsOneKeyframeRequest() {
	// 350ms, not the tighter 100ms first tried here: waitForAsyncDecode() below already burns 200ms on
	// every TiledImage delivery (see its own comment), and that clock starts at onVideoUnitReceived(), not
	// at decode completion - so a stall threshold shorter than the decode wait would already have tripped
	// by the time the first assertion below even runs. Same reasoning, same margin, as the sibling stale-
	// drop test (watchedStreamGoingSilentIsDroppedAsStale).
	VideoGrid grid;
	grid.setStallRefreshTimeoutMsecForTesting(350);
	grid.setStaleStreamTimeoutMsecForTesting(8000);

	QSignalSpy needed(&grid, &VideoGrid::keyframeNeeded);

	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_SOURCE_UNKNOWN,
						MumbleProto::VideoState_Codec_TiledImage);
	grid.setWatching(SENDER, STREAM, true);

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();

	QCOMPARE(needed.count(), 0);

	// Real silence, past the (shrunk) stall threshold but nowhere near the (deliberately lengthened, for
	// this test) stale-drop one.
	QTest::qWait(400);

	QCOMPARE(needed.count(), 1);
	QCOMPARE(needed.at(0).at(0).toUInt(), SENDER);
	QCOMPARE(needed.at(0).at(1).toUInt(), STREAM);

	// Only the drop threshold removes the surface, and this test kept that far away - the stall request
	// is a nudge, not a removal.
	QVERIFY(!grid.surfaceFor(SENDER, STREAM).isNull());

	// Continued silence for the same stall must not spam further requests.
	QTest::qWait(400);
	QCOMPARE(needed.count(), 1);

	// A fresh unit resets the stall clock, so the next silence earns its own request.
	grid.onVideoUnitReceived(SENDER, STREAM, 1, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(needed.count(), 1);

	QTest::qWait(400);
	QCOMPARE(needed.count(), 2);
}

void TestVideoGrid::lateNetworkTilesCannotOverwriteNewPixels() {
	VideoGrid grid;
	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_TiledImage);
	QImage blue(32, 32, QImage::Format_RGB32);
	blue.fill(Qt::blue);
	QImage red(32, 32, QImage::Format_RGB32);
	red.fill(Qt::red);
	auto jpeg = [](const QImage &image) {
		QByteArray bytes;
		QBuffer buffer(&bytes);
		buffer.open(QIODevice::WriteOnly);
		image.save(&buffer, "JPEG");
		return bytes;
	};
	grid.onVideoUnitReceived(SENDER, STREAM, 20, true, 0, 0, jpeg(blue));
	grid.onVideoUnitReceived(SENDER, STREAM, 19, true, 0, 0, jpeg(red));
	waitForAsyncDecode();
	QVERIFY(grid.surfaceFor(SENDER, STREAM).pixelColor(0, 0).blue() > 200);
}

void TestVideoGrid::resizingPreservesWatchingAndDiscardsOldPixels() {
	VideoGrid grid;
	announce(grid, SENDER, 10, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Window);
	QSignalSpy subscriptions(&grid, &VideoGrid::watchToggled);
	grid.setStreamCodec(SENDER, 11, MumbleProto::VideoState_SourceKind_Window,
						MumbleProto::VideoState_Codec_TiledImage);
	// The replaced stream's subscription is withdrawn before the new one is requested - see
	// aReplacedStreamWithdrawsTheOldSubscription() for why the withdrawal matters.
	QCOMPARE(subscriptions.count(), 2);
	QCOMPARE(subscriptions.at(0).at(1).toUInt(), 10u);
	QVERIFY(!subscriptions.at(0).at(2).toBool());
	QCOMPARE(subscriptions.at(1).at(1).toUInt(), 11u);
	QVERIFY(subscriptions.at(1).at(2).toBool());
	QVERIFY(grid.surfaceFor(SENDER, 10).isNull());
	QImage small(32, 16, QImage::Format_RGB32);
	small.fill(Qt::red);
	QByteArray bytes;
	QBuffer buffer(&bytes);
	buffer.open(QIODevice::WriteOnly);
	small.save(&buffer, "JPEG");
	grid.onVideoUnitReceived(SENDER, 11, 0, true, 0, 0, bytes);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, 11).size(), QSize(32, 16));
}

// The grid cannot tell on its own that a sender has left the server - it only ever sees opaque session
// ids - so MainWindow reconciles it against the real user list and removes whatever belongs to a session
// that is gone (see MainWindow::pruneDepartedVideoSenders). That sweep is only as good as this list, and
// two properties of it matter: a sender holding several streams must appear once rather than once per
// stream, and an unwatched stream must appear at all - an unwatched tile is exactly the case no
// silence-based watchdog is allowed to clean up, so if it were missing here nothing would ever remove it.
void TestVideoGrid::senderSessionsReportsEachSessionOnceWatchedOrNot() {
	VideoGrid grid;

	QCOMPARE(grid.senderSessions().size(), std::size_t(0));

	// Two streams from one sender - a camera and a screen - and one of them left unwatched.
	grid.setStreamCodec(SENDER, 1, MumbleProto::VideoState_SourceKind_Camera, MumbleProto::VideoState_Codec_VP8);
	grid.setWatching(SENDER, 1, true);
	grid.setStreamCodec(SENDER, 2, MumbleProto::VideoState_SourceKind_Display,
						MumbleProto::VideoState_Codec_TiledImage);

	std::vector< unsigned int > sessions = grid.senderSessions();
	QCOMPARE(sessions.size(), std::size_t(1));
	QCOMPARE(sessions.front(), SENDER);

	// A second, different sender is its own entry.
	const unsigned int other = SENDER + 1;
	grid.setStreamCodec(other, 1, MumbleProto::VideoState_SourceKind_Camera, MumbleProto::VideoState_Codec_VP8);

	sessions = grid.senderSessions();
	QCOMPARE(sessions.size(), std::size_t(2));
	QVERIFY(std::find(sessions.begin(), sessions.end(), SENDER) != sessions.end());
	QVERIFY(std::find(sessions.begin(), sessions.end(), other) != sessions.end());

	// And dropping one sender's tiles - what the sweep itself does - takes every stream of theirs with it,
	// leaving the other sender untouched.
	grid.removeSender(SENDER);

	sessions = grid.senderSessions();
	QCOMPARE(sessions.size(), std::size_t(1));
	QCOMPARE(sessions.front(), other);
}

// Hover show/hide of the control bars must not happen inside Qt's own mouse and enter/leave dispatch.
// updateHoveredBar() shows and hides real QWidgets, and doing that while
// QApplicationPrivate::dispatchEnterLeave() is still walking the widgets it decided to notify mutates the
// hierarchy underneath that walk - which a Kubuntu tester hit as a hard SIGSEGV inside Qt's own
// invalidateGraphicsEffectsRecursively(), just from hovering the splitter beside the video panel. So the
// property under test is the timing itself: an enter event must leave the hover state alone until the
// event loop turns, and only then apply it.
void TestVideoGrid::hoverEventsDoNotTouchWidgetsInsideQtsOwnDispatch() {
	VideoGrid grid;
	grid.resize(640, 360);

	// One announced (unwatched, so it needs no decode) stream, which claims a cell and so gives the grid
	// a slot for the cursor to be over at all.
	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_Camera,
						MumbleProto::VideoState_Codec_VP8);
	QCOMPARE(grid.senderCount(), 1);

	QCOMPARE(grid.hoveredSlotForTesting(), -1);

	// Delivered the way Qt delivers it - through the event system, not by calling enterEvent() directly -
	// so this exercises the real path the crash came in on.
	const QPointF inside(320.0, 180.0);
	QEnterEvent enter(inside, inside, grid.mapToGlobal(inside));
	QCoreApplication::sendEvent(&grid, &enter);

	// Still untouched: the widget work has been posted, not performed. This is the assertion that fails if
	// the handler ever goes back to calling updateHoveredBar() synchronously.
	QCOMPARE(grid.hoveredSlotForTesting(), -1);

	// And it does actually happen, one turn of the event loop later - deferring must not mean dropping.
	QCoreApplication::processEvents();
	QCOMPARE(grid.hoveredSlotForTesting(), 0);

	// Leaving is deferred the same way, and lands the same way.
	QEvent leave(QEvent::Leave);
	QCoreApplication::sendEvent(&grid, &leave);
	QCOMPARE(grid.hoveredSlotForTesting(), 0);

	QCoreApplication::processEvents();
	QCOMPARE(grid.hoveredSlotForTesting(), -1);

	// A burst of hovering - what dragging along the splitter actually produces - must coalesce rather than
	// pile up, and must leave the grid in one consistent state rather than crashing part-way through.
	for (int i = 0; i < 50; ++i) {
		QEnterEvent repeatedEnter(inside, inside, grid.mapToGlobal(inside));
		QCoreApplication::sendEvent(&grid, &repeatedEnter);

		QEvent repeatedLeave(QEvent::Leave);
		QCoreApplication::sendEvent(&grid, &repeatedLeave);
	}

	QCoreApplication::processEvents();

	// Last thing delivered was a leave, so nothing is hovered.
	QCOMPARE(grid.hoveredSlotForTesting(), -1);
}

// resizeEvent() calls relayout() unconditionally, and relayout() reaches the hover update - so dragging a
// splitter beside the video panel runs it on every resize tick, dozens a second. It used to hide every bar
// and re-show one on each of those, even though the hovered tile had not changed and only the geometry
// had. That is a lot of hide/show churn on widgets Qt is simultaneously busy resizing and repainting,
// which is the condition both crashes in this area came out of. So: a resize must do no visibility work.
void TestVideoGrid::resizingDoesNotChurnTheHoverBarsVisibility() {
	VideoGrid grid;
	grid.resize(640, 360);

	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_Camera,
						MumbleProto::VideoState_Codec_VP8);

	// Settle the hover state first, so what follows measures resizing alone.
	const QPointF inside(320.0, 180.0);
	QEnterEvent enter(inside, inside, grid.mapToGlobal(inside));
	QCoreApplication::sendEvent(&grid, &enter);
	QCoreApplication::processEvents();

	const int settled         = grid.hoveredBarAppliedCountForTesting();
	const int settledRelayout = grid.relayoutControlsCallCountForTesting();
	QVERIFY(settled > 0);

	// A drag's worth of resizes. The event is sent explicitly as well as the widget actually being
	// resized: this grid is never shown, and an unshown widget does not get resize events delivered to it
	// on its own - without this the loop would exercise nothing at all and the assertion below would pass
	// for entirely the wrong reason.
	for (int i = 0; i < 50; ++i) {
		const QSize before = grid.size();
		grid.resize(640 - i, 360);

		QResizeEvent resize(grid.size(), before);
		QCoreApplication::sendEvent(&grid, &resize);
	}

	QCoreApplication::processEvents();

	// The resize path really did run - relayoutControls() is on the far side of relayout(), the same call
	// that reaches the hover update. Asserted so that this test cannot quietly become vacuous.
	QVERIFY(grid.relayoutControlsCallCountForTesting() > settledRelayout);

	// And not one of those resizes touched a bar's visibility: same hovered tile, same set of bars, only
	// the geometry moved.
	QCOMPARE(grid.hoveredBarAppliedCountForTesting(), settled);

	// But a real change still gets through - the early return must not be a way to go permanently stale.
	// A second stream is a structural change (a bar is created), which invalidates the decision.
	grid.setStreamCodec(SENDER, STREAM + 1, MumbleProto::VideoState_SourceKind_Display,
						MumbleProto::VideoState_Codec_TiledImage);
	QCoreApplication::processEvents();

	QVERIFY(grid.hoveredBarAppliedCountForTesting() > settled);
}


// After a clean off/on toggle the sender's restart carries a fresh stream id, so the old surface is
// already gone by the time the new one is announced - the existing same-surface resume cannot fire. A
// viewer who was watching should keep watching across that toggle rather than being dropped to a
// placeholder they have to click again.
void TestVideoGrid::aToggledShareResumesWatchingWithinTheGraceWindow() {
	VideoGrid grid;

	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_VP8, MumbleProto::VideoState_SourceKind_Camera);
	grid.removeSender(SENDER, 1); // the share is toggled off - end arrives, surface removed

	QSignalSpy toggled(&grid, &VideoGrid::watchToggled);

	// Toggled back on as a new stream. Not via the announce() helper, which would force watching on
	// regardless - the point is that the resume happens on its own.
	grid.setStreamCodec(SENDER, 2, MumbleProto::VideoState_SourceKind_Camera, MumbleProto::VideoState_Codec_VP8);

	bool resumed = false;
	for (const QList< QVariant > &sig : toggled) {
		if (sig.at(1).toUInt() == 2u && sig.at(2).toBool()) {
			resumed = true;
		}
	}

	QVERIFY2(resumed, "a camera restart within the grace window did not resume watching");
}

// Resuming is per source kind: closing a camera must not re-arm watching for a screen share the viewer
// never opened, and vice versa.
void TestVideoGrid::aRestartOfADifferentKindDoesNotResume() {
	VideoGrid grid;

	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Camera);
	grid.removeSender(SENDER, 1);

	QSignalSpy toggled(&grid, &VideoGrid::watchToggled);

	// A screen share from the same sender - a different kind - must not inherit the camera's watch.
	grid.setStreamCodec(SENDER, 2, MumbleProto::VideoState_SourceKind_Display, MumbleProto::VideoState_Codec_TiledImage);

	bool resumed = false;
	for (const QList< QVariant > &sig : toggled) {
		if (sig.at(1).toUInt() == 2u && sig.at(2).toBool()) {
			resumed = true;
		}
	}

	QVERIFY2(!resumed, "a screen share resumed a watch that only a camera had held");
}

// A sender who left entirely is not resumed even if a later stream reuses the session id.
void TestVideoGrid::aRestartFromADepartedSenderDoesNotResume() {
	VideoGrid grid;

	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_VP8, MumbleProto::VideoState_SourceKind_Camera);
	grid.removeSender(SENDER); // the whole sender is gone, not just one stream

	QSignalSpy toggled(&grid, &VideoGrid::watchToggled);

	grid.setStreamCodec(SENDER, 2, MumbleProto::VideoState_SourceKind_Camera, MumbleProto::VideoState_Codec_VP8);

	bool resumed = false;
	for (const QList< QVariant > &sig : toggled) {
		if (sig.at(1).toUInt() == 2u && sig.at(2).toBool()) {
			resumed = true;
		}
	}

	QVERIFY2(!resumed, "a departed sender's later stream resumed watching");
}

// The point of picture-in-picture is that the feed moves out of the grid, so the tile must stop holding a
// cell while it is out - drawing it in both places is what made the first attempt at this annoying rather
// than useful - and must come back when the window closes.
void TestVideoGrid::aPoppedOutTileLeavesTheGrid() {
	VideoGrid grid;
	grid.resize(320, 180);

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	announce(grid, SENDER, STREAM);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();

	QCOMPARE(grid.senderCount(), 1);
	QVERIFY(!grid.isPoppedOut(SENDER, STREAM));
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(0));

	grid.popOutSurface(SENDER, STREAM);

	QVERIFY(grid.isPoppedOut(SENDER, STREAM));
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(1));

	// Gone from the grid: it occupies no cell, so nothing is laid out around it.
	QCOMPARE(grid.senderCount(), 0);

	// But still a live surface - the stream did not end, it moved.
	QVERIFY(!grid.surfaceFor(SENDER, STREAM).isNull());

	grid.popInSurface(SENDER, STREAM);

	QVERIFY(!grid.isPoppedOut(SENDER, STREAM));
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(0));
	QCOMPARE(grid.senderCount(), 1);

	// And a stream that ends while out takes its window with it rather than leaving one showing a frozen
	// last frame, which is the whole complaint the stale-stream handling exists for.
	grid.popOutSurface(SENDER, STREAM);
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(1));
	grid.removeSender(SENDER, STREAM);
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(0));

	QTest::qWait(50);
}

// Several at once, each its own window, which is the difference between this and fullscreen.
void TestVideoGrid::severalTilesCanBePoppedOutAtOnce() {
	VideoGrid grid;
	grid.resize(320, 180);

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::blue);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	// Three streams: two from one sender, one from another. The two from one sender have to be of
	// different kinds - a second stream of the same kind is a restart and replaces the first, which is
	// what aRestartedStreamOfTheSameKindReplacesTheOld covers.
	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Camera);
	announce(grid, SENDER, 2, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Display);
	announce(grid, SENDER + 1, 1, MumbleProto::VideoState_Codec_TiledImage,
			 MumbleProto::VideoState_SourceKind_Camera);

	for (const auto &pair : { std::make_pair(SENDER, 1u), std::make_pair(SENDER, 2u),
							  std::make_pair(SENDER + 1, 1u) }) {
		grid.onVideoUnitReceived(pair.first, pair.second, 0, true, 0, 0, encoded);
	}
	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), 3);

	grid.popOutSurface(SENDER, 1);
	grid.popOutSurface(SENDER + 1, 1);

	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(2));
	QVERIFY(grid.isPoppedOut(SENDER, 1));
	QVERIFY(grid.isPoppedOut(SENDER + 1, 1));

	// The one left behind is the only one still holding a cell.
	QVERIFY(!grid.isPoppedOut(SENDER, 2));
	QCOMPARE(grid.senderCount(), 1);

	// Popping the same one again is not a second window.
	grid.popOutSurface(SENDER, 1);
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(2));

	// A sender leaving closes every window of theirs and leaves the other sender's alone.
	grid.removeSender(SENDER);
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(1));
	QVERIFY(grid.isPoppedOut(SENDER + 1, 1));

	QTest::qWait(50);
}

// A sender who turns their phone cannot keep the same stream id: the frame shape changes, and none of
// the codecs here can change shape mid-stream, so the share restarts under a new id - the Android client
// announces the new one before withdrawing the old, exactly as this client's own resize path does.
//
// Both presentations are keyed by sender *and* stream id, so a turn used to close the picture-in-picture
// window and drop the fullscreen focus as though the share had ended, putting the viewer back in front of
// the main window every single time the phone moved. The presentation has to follow the stream.
void TestVideoGrid::aPoppedOutWindowFollowsARotatedStream() {
	VideoGrid grid;
	grid.resize(320, 180);

	QImage landscape(48, 24, QImage::Format_RGB32);
	landscape.fill(Qt::green);

	QByteArray wide;
	QBuffer wideBuffer(&wide);
	wideBuffer.open(QIODevice::WriteOnly);
	QVERIFY(landscape.save(&wideBuffer, "JPEG", 90));
	wideBuffer.close();

	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Display);
	grid.onVideoUnitReceived(SENDER, 1, 0, true, 0, 0, wide);
	waitForAsyncDecode();

	grid.popOutSurface(SENDER, 1);
	QVERIFY(grid.isPoppedOut(SENDER, 1));
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(1));

	// The phone turns.
	grid.setStreamCodec(SENDER, 2, MumbleProto::VideoState_SourceKind_Display,
						MumbleProto::VideoState_Codec_TiledImage);

	// Still exactly one window, now showing the new stream: not a closed one, and not a second one.
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(1));
	QVERIFY(grid.isPoppedOut(SENDER, 2));
	QVERIFY(!grid.isPoppedOut(SENDER, 1));

	// And still out of the grid, rather than having reflowed back into it.
	QCOMPARE(grid.senderCount(), 0);

	// The old stream's end arriving afterwards concerns a surface that no longer exists, and must not
	// take the window with it on its way past.
	grid.removeSender(SENDER, 1);
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(1));
	QVERIFY(grid.isPoppedOut(SENDER, 2));

	// A portrait frame on the new stream reaches the window that carried over.
	QImage portrait(24, 48, QImage::Format_RGB32);
	portrait.fill(Qt::blue);

	QByteArray tall;
	QBuffer tallBuffer(&tall);
	tallBuffer.open(QIODevice::WriteOnly);
	QVERIFY(portrait.save(&tallBuffer, "JPEG", 90));
	tallBuffer.close();

	grid.onVideoUnitReceived(SENDER, 2, 0, true, 0, 0, tall);
	waitForAsyncDecode();

	QCOMPARE(grid.surfaceFor(SENDER, 2).size(), QSize(24, 48));
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(1));

	// Closing it by hand still works, and the tile returns to the grid under its new id.
	grid.popInSurface(SENDER, 2);
	QCOMPARE(grid.poppedOutCountForTesting(), std::size_t(0));
	QCOMPARE(grid.senderCount(), 1);

	QTest::qWait(50);
}

// The same turn, watched fullscreen instead of in its own window. validateFocus() runs on every
// relayout() and drops the focus when the focused key no longer resolves - or resolves to a surface with
// no picture yet - which is both halves of what a replacement looks like for the moment before its first
// frame decodes.
void TestVideoGrid::fullscreenFollowsARotatedStream() {
	VideoGrid grid;
	grid.resize(320, 180);
	grid.show();
	QVERIFY(QTest::qWaitForWindowExposed(&grid));

	QImage landscape(48, 24, QImage::Format_RGB32);
	landscape.fill(Qt::green);

	QByteArray wide;
	QBuffer wideBuffer(&wide);
	wideBuffer.open(QIODevice::WriteOnly);
	QVERIFY(landscape.save(&wideBuffer, "JPEG", 90));
	wideBuffer.close();

	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Display);
	grid.onVideoUnitReceived(SENDER, 1, 0, true, 0, 0, wide);
	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), 1);

	QTest::mouseDClick(&grid, Qt::LeftButton, Qt::NoModifier, grid.rect().center());
	QVERIFY(grid.hasFocusedTile());

	// The phone turns.
	grid.setStreamCodec(SENDER, 2, MumbleProto::VideoState_SourceKind_Display,
						MumbleProto::VideoState_Codec_TiledImage);

	// Without the handover, this is where the viewer was dropped back into the grid.
	QVERIFY(grid.hasFocusedTile());

	// The tile also keeps its cell across the gap rather than falling out of the layout and back in.
	QCOMPARE(grid.senderCount(), 1);

	QImage portrait(24, 48, QImage::Format_RGB32);
	portrait.fill(Qt::blue);

	QByteArray tall;
	QBuffer tallBuffer(&tall);
	tallBuffer.open(QIODevice::WriteOnly);
	QVERIFY(portrait.save(&tallBuffer, "JPEG", 90));
	tallBuffer.close();

	grid.onVideoUnitReceived(SENDER, 2, 0, true, 0, 0, tall);
	waitForAsyncDecode();

	// And it is still fullscreen once the new stream is actually painting.
	QVERIFY(grid.hasFocusedTile());
	QCOMPARE(grid.surfaceFor(SENDER, 2).size(), QSize(24, 48));

	grid.clearFocusedTile();
	QVERIFY(!grid.hasFocusedTile());

	QTest::qWait(50);
}

// Subscribing to the replacement costs a round trip, and then the sender's next keyframe has to arrive,
// so there is a real gap in which the new surface has no picture. Painting black through it is what made
// a turned phone look like the share had dropped and come back. The outgoing frame is held instead -
// which is also what this client already does when a VP8 reference goes missing: freeze, do not blank.
void TestVideoGrid::aReplacedStreamKeepsShowingTheOutgoingPicture() {
	VideoGrid grid;
	grid.resize(320, 180);

	QImage landscape(48, 24, QImage::Format_RGB32);
	landscape.fill(Qt::green);

	QByteArray wide;
	QBuffer wideBuffer(&wide);
	wideBuffer.open(QIODevice::WriteOnly);
	QVERIFY(landscape.save(&wideBuffer, "JPEG", 90));
	wideBuffer.close();

	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Display);
	grid.onVideoUnitReceived(SENDER, 1, 0, true, 0, 0, wide);
	waitForAsyncDecode();
	QCOMPARE(grid.displayedImageForTesting(SENDER, 1).size(), QSize(48, 24));

	// The phone turns.
	grid.setStreamCodec(SENDER, 2, MumbleProto::VideoState_SourceKind_Display,
						MumbleProto::VideoState_Codec_TiledImage);

	// The replacement's own picture is empty - its decoder state is clean, as it must be - but what the
	// viewer sees is still the last frame of the share rather than black.
	QVERIFY2(grid.surfaceFor(SENDER, 2).isNull(), "the replacement started with a picture it never decoded");
	QCOMPARE(grid.displayedImageForTesting(SENDER, 2).size(), QSize(48, 24));

	QImage portrait(24, 48, QImage::Format_RGB32);
	portrait.fill(Qt::blue);

	QByteArray tall;
	QBuffer tallBuffer(&tall);
	tallBuffer.open(QIODevice::WriteOnly);
	QVERIFY(portrait.save(&tallBuffer, "JPEG", 90));
	tallBuffer.close();

	grid.onVideoUnitReceived(SENDER, 2, 0, true, 0, 0, tall);
	waitForAsyncDecode();

	// And the held frame is dropped the moment there is a real one, rather than lingering at the wrong
	// shape behind the new picture.
	QCOMPARE(grid.displayedImageForTesting(SENDER, 2).size(), QSize(24, 48));
	QCOMPARE(grid.surfaceFor(SENDER, 2).size(), QSize(24, 48));
}

// VP8, VP9 and H.264 carry their dimensions on every keyframe, and libvpx reinitialises on one, so a
// whole-frame stream can change shape without taking a new stream id at all - which is what would let a
// phone being turned cost the viewer nothing. The receiver has to absorb it: the decoded frame replaces
// the picture outright, where growToFit() would only ever have grown the canvas to the union of the two
// shapes and left a strip of the old landscape picture beside the new portrait one.
void TestVideoGrid::aWholeFrameStreamCanChangeShapeWithoutANewStreamId() {
	VpxEncoder landscapeEncoder;
	landscapeEncoder.setBitrate(600);
	landscapeEncoder.setFramerate(30);

	SyntheticVideoSource landscapeSource(64, 32);
	landscapeSource.setChangeRatio(100);

	const auto wide = landscapeEncoder.encode(landscapeSource.render(0), STREAM, 0, 0, true);
	QVERIFY(!wide.empty());

	VideoGrid grid;
	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8, MumbleProto::VideoState_SourceKind_Display);
	deliverFrame(grid, wide, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(64, 32));

	// A real sender rebuilds its encoder to change shape - libvpx's is fixed at its first frame's size -
	// but keeps the same stream id, so nothing here is re-announced and no surface is replaced.
	VpxEncoder portraitEncoder;
	portraitEncoder.setBitrate(600);
	portraitEncoder.setFramerate(30);

	SyntheticVideoSource portraitSource(32, 64);
	portraitSource.setChangeRatio(100);

	const auto tall = portraitEncoder.encode(portraitSource.render(0), STREAM, 1, 1, true);
	QVERIFY(!tall.empty());

	deliverFrame(grid, tall, SENDER, STREAM, MumbleProto::VideoState_Codec_VP8);

	// Exactly the new shape. 64x64 here would be the union growToFit() used to produce, with a column of
	// the old picture still in it.
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(32, 64));
	QCOMPARE(grid.senderCount(), 1);
}

// "Hide other people's video" has to be reversible, and the first attempt was not: it dropped the
// surfaces, so turning it off showed nothing at all until somebody happened to start a new share. The
// surfaces stay and simply hold no cell, which is what lets them come straight back.
void TestVideoGrid::hidingOtherPeoplesVideoKeepsItToPutBack() {
	VideoGrid grid;
	grid.resize(320, 180);

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::magenta);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	announce(grid, SENDER, STREAM);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();

	QCOMPARE(grid.senderCount(), 1);
	QVERIFY(!grid.remoteVideoHidden());

	QSignalSpy watching(&grid, &VideoGrid::watchToggled);

	grid.setRemoteVideoHidden(true);

	// Nothing on screen, and nothing being received either - hiding unwatches, which is what stops the
	// stream arriving and withdraws any share audio that followed it.
	QVERIFY(grid.remoteVideoHidden());
	QCOMPARE(grid.senderCount(), 0);
	QVERIFY(!watching.isEmpty());
	QCOMPARE(watching.last().at(2).toBool(), false);

	// The stream is kept rather than thrown away: that is the whole difference. Its decoded picture is
	// freed like any unwatched stream's (VideoGrid::releasePicture()), but the surface stays tracked.
	QVERIFY2(grid.senderSessions() == std::vector< unsigned int >{ SENDER },
			 "the surface was dropped instead of hidden");

	// A share starting while hidden does not flash into view. Announced rather than announce()d: a real
	// one arrives unwatched, as a placeholder would, and nobody clicks the eyeball on a tile they cannot
	// see.
	grid.setStreamCodec(SENDER + 1, STREAM, MumbleProto::VideoState_SourceKind_Camera,
						MumbleProto::VideoState_Codec_TiledImage);
	QCOMPARE(grid.senderCount(), 0);

	watching.clear();
	grid.setRemoteVideoHidden(false);

	// Both of them back - the one that was there before and the one that started meanwhile.
	QVERIFY(!grid.remoteVideoHidden());
	QCOMPARE(grid.senderCount(), 2);

	// And what was being watched is being watched again.
	bool resumed = false;
	for (int i = 0; i < watching.count(); ++i) {
		if (watching.at(i).at(0).toUInt() == SENDER && watching.at(i).at(2).toBool()) {
			resumed = true;
		}
	}
	QVERIFY2(resumed, "watching was not resumed for the stream that had been watched");

	QTest::qWait(50);
}

// Your own tiles fullscreen on a double-click exactly as everybody else's do: own camera first, own screen
// after it, whichever of them is clicked.
void TestVideoGrid::doubleClickingYourOwnTileFullscreensIt() {
	VideoGrid grid;
	grid.resize(320, 180);
	grid.show();
	QVERIFY(QTest::qWaitForWindowExposed(&grid));

	QImage screen(64, 36, QImage::Format_RGB32);
	screen.fill(Qt::green);
	grid.setSelfScreenFrame(screen);

	QTest::mouseDClick(&grid, Qt::LeftButton, Qt::NoModifier, grid.rect().center());
	QVERIFY(grid.hasFocusedTile());

	// And it is really up, and stays up while the preview keeps updating, as a live share's does.
	const auto fullscreenWindow = [&grid]() -> QWidget * {
		for (QWidget *candidate : QApplication::topLevelWidgets()) {
			if (candidate != &grid && candidate->isVisible()) {
				return candidate;
			}
		}
		return nullptr;
	};
	QTRY_VERIFY(fullscreenWindow());
	for (int i = 0; i < 5; ++i) {
		screen.fill(i % 2 ? Qt::green : Qt::darkGreen);
		grid.setSelfScreenFrame(screen);
		QTest::qWait(20);
	}
	QVERIFY(grid.hasFocusedTile());
	QVERIFY(fullscreenWindow());

	// The same double-click again goes back to the grid.
	QTest::mouseDClick(&grid, Qt::LeftButton, Qt::NoModifier, grid.rect().center());
	QVERIFY(!grid.hasFocusedTile());

	// With the camera on as well, the screen is the second cell; the first is the camera.
	QImage camera(64, 36, QImage::Format_RGB32);
	camera.fill(Qt::blue);
	grid.setSelfCameraFrame(camera);
	QCOMPARE(grid.tileCount(), 2);

	QTest::mouseDClick(&grid, Qt::LeftButton, Qt::NoModifier, QPoint(grid.width() * 3 / 4, grid.height() / 2));
	QVERIFY(grid.hasFocusedTile());
	QTest::keyClick(&grid, Qt::Key_Escape);
	QVERIFY(!grid.hasFocusedTile());

	QTest::mouseDClick(&grid, Qt::LeftButton, Qt::NoModifier, QPoint(grid.width() / 4, grid.height() / 2));
	QVERIFY(grid.hasFocusedTile());
	grid.clearFocusedTile();
}

// The count of people watching you is painted on your own tile at all times, not only in the control bar
// that appears while the mouse is over it.
void TestVideoGrid::yourOwnTileShowsWhoIsWatchingWithoutHovering() {
	VideoGrid grid;
	grid.resize(320, 180);
	grid.show();
	QVERIFY(QTest::qWaitForWindowExposed(&grid));

	QImage screen(320, 180, QImage::Format_RGB32);
	screen.fill(Qt::green);
	grid.setSelfScreenFrame(screen);

	// The mouse is not over the grid, so no hover bar is up to show the count instead.
	QEvent leave(QEvent::Leave);
	QApplication::sendEvent(&grid, &leave);
	QTRY_VERIFY(grid.hoveredSlotForTesting() < 0);

	// The badge's corner: top right of the picture. Something other than the plain picture is drawn there.
	const QRect corner(grid.width() - 40, 0, 40, 24);
	const auto cornerOf = [&]() { return grid.grab().toImage().copy(corner); };

	QImage plain(corner.size(), QImage::Format_RGB32);
	plain.fill(Qt::green);

	const QImage nobody = cornerOf().convertToFormat(QImage::Format_RGB32);
	QVERIFY(nobody != plain);

	// And it is the count: someone starting to watch changes it, still without any hover.
	grid.setOwnViewers(true, { VideoGrid::Viewer{ QStringLiteral("Alice"), 150 } });
	QTRY_VERIFY(cornerOf().convertToFormat(QImage::Format_RGB32) != nobody);
}

// A popped-out window is moved by dragging its picture. On Wayland that is the compositor's move, started
// through QWindow::startSystemMove(); the offscreen platform the tests run on has none, which exercises the
// fallback that moves the window itself. Either way, a double-click still pops the stream back in.
void TestVideoGrid::aPoppedOutWindowCanBeDraggedByItsPicture() {
	VideoGrid grid;
	grid.resize(320, 180);

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::blue);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	announce(grid, SENDER, STREAM, MumbleProto::VideoState_Codec_TiledImage,
			 MumbleProto::VideoState_SourceKind_Display);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();

	grid.popOutSurface(SENDER, STREAM);
	QVERIFY(grid.isPoppedOut(SENDER, STREAM));

	QWidget *window = nullptr;
	for (QWidget *candidate : QApplication::topLevelWidgets()) {
		if (candidate != &grid && candidate->isVisible() && candidate->isWindow()) {
			window = candidate;
		}
	}
	QVERIFY(window);
	QVERIFY(QTest::qWaitForWindowExposed(window));

	const QPoint start   = window->pos();
	const QPoint press   = window->rect().center();
	const QPoint offset  = QPoint(60, 40);
	const auto sendMouse = [window](QEvent::Type type, const QPoint &local, Qt::MouseButton button,
									Qt::MouseButtons buttons) {
		QMouseEvent event(type, QPointF(local), QPointF(window->mapToGlobal(local)), button, buttons,
						  Qt::NoModifier);
		QApplication::sendEvent(window, &event);
	};

	sendMouse(QEvent::MouseButtonPress, press, Qt::LeftButton, Qt::LeftButton);
	// Under the drag distance: a click, which must not move anything.
	sendMouse(QEvent::MouseMove, press + QPoint(1, 0), Qt::NoButton, Qt::LeftButton);
	QCOMPARE(window->pos(), start);

	// The window moves with the pointer. Positions are global, so they are worked out from where the press
	// was rather than from the window, which is itself moving.
	const QPoint pressGlobal = window->mapToGlobal(press);
	for (int step = 1; step <= 4; ++step) {
		const QPoint global = pressGlobal + offset * step / 4;
		QMouseEvent move(QEvent::MouseMove, QPointF(window->mapFromGlobal(global)), QPointF(global), Qt::NoButton,
						 Qt::LeftButton, Qt::NoModifier);
		QApplication::sendEvent(window, &move);
	}
	QTRY_COMPARE(window->pos(), start + offset);

	sendMouse(QEvent::MouseButtonRelease, window->mapFromGlobal(pressGlobal + offset), Qt::LeftButton,
			  Qt::NoButton);

	// Moving the mouse with no button held does nothing to the window.
	sendMouse(QEvent::MouseMove, window->rect().center() + QPoint(30, 0), Qt::NoButton, Qt::NoButton);
	QCOMPARE(window->pos(), start + offset);

	QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier, window->rect().center());
	QTRY_VERIFY(!grid.isPoppedOut(SENDER, STREAM));
}

QTEST_MAIN(TestVideoGrid)
// The playout delay estimator. Pure arithmetic over two clocks, so these need no window, no decoder and
// no real time - which is the reason it was pulled out of VideoGrid in the first place.

void TestVideoGrid::anUntimedStreamIsHeldForTheOldFixedDelay() {
	PlayoutDelayEstimator estimator;

	// Before a single frame has been timed there is nothing to base a decision on, and the first seconds
	// of a stream are its worst-behaved. So it must start where the old fixed delay was rather than at
	// the floor: starting deep and shrinking is invisible, starting shallow and growing is a stutter.
	QVERIFY(!estimator.hasEstimate());
	QCOMPARE(estimator.targetMsec(), PlayoutDelayEstimator::MAXIMUM_MSEC);
	QCOMPARE(estimator.delayMsec(1000), PlayoutDelayEstimator::MAXIMUM_MSEC);
}

void TestVideoGrid::aCleanPathSettlesToTheShallowestBuffer() {
	PlayoutDelayEstimator estimator;

	// Sixty frames at a steady two frames per second of transit: every frame exactly as late as the one
	// before, which is a path with no jitter at all.
	for (int i = 0; i < 60; ++i) {
		estimator.noteArrival(i * 33, 5000 + i * 33 + 40);
	}

	QVERIFY(estimator.hasEstimate());
	QCOMPARE(estimator.minTransitMsec(), 5040);
	// Nothing is ever late, so the only thing left is the floor.
	QCOMPARE(estimator.targetMsec(), PlayoutDelayEstimator::MINIMUM_MSEC);
}

void TestVideoGrid::theBufferNeverShrinksFasterThanTheRamp() {
	PlayoutDelayEstimator estimator;

	// Driven the way presentFrame() drives it - a frame arrives, and then the delay is asked for - rather
	// than filling it up first and asking afterwards. The order matters: the delay in force starts at the
	// ceiling only because the first frames are asked about before there are enough of them to measure.
	const qint64 base  = 100000;
	const int samples  = PlayoutDelayEstimator::MINIMUM_SAMPLES;

	for (int i = 0; i < samples; ++i) {
		estimator.noteArrival(i * 33, base + i * 33 + 40);
		estimator.delayMsec(base + i * 33 + 40);
	}

	// Now there are enough frames to measure, and the measurement says the floor. The delay in force must
	// not jump there: re-timing a picture by 180 ms under the person watching it is the stutter this
	// buffer exists to prevent.
	QCOMPARE(estimator.targetMsec(), PlayoutDelayEstimator::MINIMUM_MSEC);

	const qint64 settled = base + samples * 33 + 40;
	const qint64 start   = estimator.delayMsec(settled);
	QVERIFY2(start > PlayoutDelayEstimator::MAXIMUM_MSEC - PlayoutDelayEstimator::FALL_MSEC_PER_SECOND,
			 qPrintable(QStringLiteral("delay in force was %1").arg(start)));

	// One second later it may have given up FALL_MSEC_PER_SECOND and no more.
	QCOMPARE(estimator.delayMsec(settled + 1000), start - PlayoutDelayEstimator::FALL_MSEC_PER_SECOND);

	// And it does get all the way down, in the time the ramp implies rather than instantly.
	const qint64 expected =
		(start - PlayoutDelayEstimator::MINIMUM_MSEC) * 1000 / PlayoutDelayEstimator::FALL_MSEC_PER_SECOND;
	QVERIFY(estimator.delayMsec(settled + expected / 2) > PlayoutDelayEstimator::MINIMUM_MSEC);
	QCOMPARE(estimator.delayMsec(settled + expected), PlayoutDelayEstimator::MINIMUM_MSEC);
}

void TestVideoGrid::framesArrivingLateDeepenTheBufferAtOnce() {
	PlayoutDelayEstimator estimator;

	for (int i = 0; i < 60; ++i) {
		estimator.noteArrival(i * 33, 5000 + i * 33 + 40);
	}

	const qint64 settled = 100000;
	// Ramped all the way down, so there is somewhere to rise from.
	const qint64 floor   = estimator.delayMsec(settled + 60000);
	QCOMPARE(floor, PlayoutDelayEstimator::MINIMUM_MSEC);

	// Now a fifth of the frames arrive 80 ms late, which is what a re-sent fragment looks like from here:
	// the frame is not lost, it is simply later than the ones around it. A fifth rather than a tenth
	// because the window still holds the sixty well-behaved frames above, and a measurement at the 95th
	// percentile is supposed to ignore a population smaller than a twentieth - showing one frame in fifty
	// late costs one frame, and deepening the buffer for it costs every frame.
	for (int i = 60; i < 160; ++i) {
		const qint64 lateness = (i % 5 == 0) ? 80 : 0;
		estimator.noteArrival(i * 33, 5000 + i * 33 + 40 + lateness);
	}

	// The measurement has to notice, and the delay in force has to follow it immediately - upwards there
	// is no ramp, because too little buffer shows frames before the frames they come after.
	QVERIFY2(estimator.targetMsec() > floor + 40,
			 qPrintable(QStringLiteral("target was %1").arg(estimator.targetMsec())));
	QCOMPARE(estimator.delayMsec(settled + 60000), estimator.targetMsec());
	// Still never worse than the constant it replaced.
	QVERIFY(estimator.targetMsec() <= PlayoutDelayEstimator::MAXIMUM_MSEC);
}

void TestVideoGrid::aFasterPathThrowsAwayWhatWasMeasuredBefore() {
	PlayoutDelayEstimator estimator;

	// A stream where a quarter of the frames are 90 ms later than the rest, so there is a measurement
	// worth throwing away.
	for (int i = 0; i < 120; ++i) {
		const qint64 lateness = (i % 4 == 0) ? 90 : 0;
		estimator.noteArrival(i * 33, 5000 + i * 33 + 100 + lateness);
	}

	QCOMPARE(estimator.minTransitMsec(), 5100);
	QVERIFY2(estimator.targetMsec() > PlayoutDelayEstimator::MINIMUM_MSEC + 40,
			 qPrintable(QStringLiteral("target was %1").arg(estimator.targetMsec())));

	// Then a frame arrives far sooner than anything before it. Capture timestamps are not a wall clock,
	// so this is what a changed clock relationship looks like, and every lateness recorded against the old
	// minimum is a measurement of nothing now. It must be discarded rather than kept and scaled.
	estimator.noteArrival(120 * 33, 5000 + 120 * 33 + 10);
	QCOMPARE(estimator.minTransitMsec(), 5010);

	// Discarded, so there is not enough left to believe: back to the ceiling until it has been measured
	// again, which is the same caution as at the start of a stream.
	QCOMPARE(estimator.targetMsec(), PlayoutDelayEstimator::MAXIMUM_MSEC);

	// And measuring it again, now against the new relationship, settles it where the new path deserves.
	for (int i = 121; i < 200; ++i) {
		estimator.noteArrival(i * 33, 5000 + i * 33 + 10);
	}

	QCOMPARE(estimator.targetMsec(), PlayoutDelayEstimator::MINIMUM_MSEC);
}

#include "TestVideoGrid.moc"

// A sender that stops and restarts a camera announces a fresh stream id. If the end of the old stream was
// lost on the way - a dropped control message - the viewer would otherwise keep the old surface as a
// stuck last frame beside the new picture. The newer announcement of the same kind wins.
void TestVideoGrid::aRestartedStreamOfTheSameKindReplacesTheOld() {
	VideoGrid grid;

	QImage frame(64, 64, QImage::Format_RGB32);
	frame.fill(Qt::red);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(frame.save(&buffer, "JPEG", 90));
	buffer.close();

	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Camera);
	grid.onVideoUnitReceived(SENDER, 1, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, 1).size(), QSize(64, 64));

	// No removeSender(SENDER, 1) in between: the end-of-stream never arrived.
	announce(grid, SENDER, 2, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Camera);

	QVERIFY2(grid.surfaceFor(SENDER, 1).isNull(), "the stale camera surface survived a camera restart");

	// One tile, not none: the replacement holds the cell its predecessor held until its own first frame
	// arrives. This asserted 0 for as long as a watched-but-blank surface held no cell at all, which
	// meant every restart reflowed the whole grid out and back - and a phone being turned restarts the
	// share on every turn. See Surface::awaitingReplacementPicture.
	QCOMPARE(grid.senderCount(), 1);

	grid.onVideoUnitReceived(SENDER, 2, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, 2).size(), QSize(64, 64));
	QCOMPARE(grid.senderCount(), 1);
}

// The placeholder tile said "Click to watch", and a click did nothing: only the small eyeball in the
// hover bar at the bottom right, or a double-click, actually started watching. The placeholder is the
// button now.
void TestVideoGrid::aSingleClickOnAPlaceholderStartsWatching() {
	VideoGrid grid;
	grid.resize(320, 180);
	grid.show();
	QVERIFY(QTest::qWaitForWindowExposed(&grid));

	QSignalSpy toggled(&grid, &VideoGrid::watchToggled);

	grid.setStreamCodec(SENDER, STREAM, MumbleProto::VideoState_SourceKind_Display,
						MumbleProto::VideoState_Codec_TiledImage);
	QCOMPARE(grid.senderCount(), 1);

	// The one placeholder fills the whole grid, so its centre is the centre of the widget.
	QTest::mouseClick(&grid, Qt::LeftButton, Qt::NoModifier, grid.rect().center());

	QCOMPARE(toggled.count(), 1);
	QCOMPARE(toggled.at(0).at(0).toUInt(), SENDER);
	QCOMPARE(toggled.at(0).at(1).toUInt(), STREAM);
	QCOMPARE(toggled.at(0).at(2).toBool(), true);

	// Watched but blank: holds no cell until the first frame lands, exactly as setWatching() would.
	QCOMPARE(grid.senderCount(), 0);

	// The second click of a double-click on that same spot must not fullscreen whatever reflowed into
	// the slot - here nothing did, but the event must be swallowed rather than treated as a fresh
	// double-click either way.
	QTest::mouseDClick(&grid, Qt::LeftButton, Qt::NoModifier, grid.rect().center());
	QVERIFY(!grid.hasFocusedTile());
	QCOMPARE(toggled.count(), 1);
}

// A plain click on a tile that is already showing a picture is not a gesture: fullscreen stays on
// double-click and on the control bar's own button, so reaching for a slider cannot fullscreen a tile.
void TestVideoGrid::aSingleClickOnAWatchedTileDoesNothing() {
	VideoGrid grid;
	grid.resize(320, 180);
	grid.show();
	QVERIFY(QTest::qWaitForWindowExposed(&grid));

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	announce(grid, SENDER, STREAM);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.senderCount(), 1);

	QSignalSpy toggled(&grid, &VideoGrid::watchToggled);

	QTest::mouseClick(&grid, Qt::LeftButton, Qt::NoModifier, grid.rect().center());

	QCOMPARE(toggled.count(), 0);
	QVERIFY(!grid.hasFocusedTile());
	QCOMPARE(grid.senderCount(), 1);

	// And a double-click still fullscreens it, the way it always did.
	QTest::mouseDClick(&grid, Qt::LeftButton, Qt::NoModifier, grid.rect().center());
	QVERIFY(grid.hasFocusedTile());
}

// When a sender's stream of one kind is replaced by a newer stream of the same kind without the old
// one's end ever arriving, the grid drops the old surface and re-watches under the new id - but it used
// to leave the server still relaying the old stream to this client, since nothing ever withdrew that
// subscription. One leaked subscription per silent restart, each still costing bandwidth for a surface
// that no longer exists.
void TestVideoGrid::aReplacedStreamWithdrawsTheOldSubscription() {
	VideoGrid grid;

	announce(grid, SENDER, 1, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Camera);

	QSignalSpy toggled(&grid, &VideoGrid::watchToggled);

	announce(grid, SENDER, 2, MumbleProto::VideoState_Codec_TiledImage, MumbleProto::VideoState_SourceKind_Camera);

	// announce() itself calls setWatching(2, true), which is a no-op if the replacement already resumed
	// watching - so exactly two signals are expected: the old id withdrawn, the new id requested.
	QCOMPARE(toggled.count(), 2);
	QCOMPARE(toggled.at(0).at(1).toUInt(), 1u);
	QCOMPARE(toggled.at(0).at(2).toBool(), false);
	QCOMPARE(toggled.at(1).at(1).toUInt(), 2u);
	QCOMPARE(toggled.at(1).at(2).toBool(), true);
}

// The fullscreen window used to keep its own QImage handle on the focused surface's canvas. QImage is
// implicitly shared, so the very next tile painted into that canvas detached it - a deep copy of the
// whole canvas, up to a 4K desktop, for every tile of a screen share. Watching one fullscreen was what
// brought the viewer's machine to its knees. The canvas's pixel buffer must stay put across a tile
// arriving while fullscreen, which it only does if nothing else is holding a handle on it.
void TestVideoGrid::fullscreenDoesNotCopyTheCanvasOnEveryTile() {
	VideoGrid grid;
	grid.resize(320, 180);
	grid.show();
	QVERIFY(QTest::qWaitForWindowExposed(&grid));

	QImage tile(32, 32, QImage::Format_RGB32);
	tile.fill(Qt::green);

	QByteArray encoded;
	QBuffer buffer(&encoded);
	buffer.open(QIODevice::WriteOnly);
	QVERIFY(tile.save(&buffer, "JPEG", 90));
	buffer.close();

	announce(grid, SENDER, STREAM);

	// Two tiles side by side, so the canvas is already its final size before fullscreen and no later
	// tile has any reason to reallocate it by growing it.
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 0, 0, encoded);
	grid.onVideoUnitReceived(SENDER, STREAM, 0, true, 32, 0, encoded);
	waitForAsyncDecode();
	QCOMPARE(grid.surfaceFor(SENDER, STREAM).size(), QSize(64, 32));

	QTest::mouseDClick(&grid, Qt::LeftButton, Qt::NoModifier, grid.rect().center());
	QVERIFY(grid.hasFocusedTile());

	// Let the fullscreen window actually show and paint once, holding whatever it is going to hold.
	QTest::qWait(150);

	// The pointer is taken through a temporary that is gone again before the next tile arrives - a
	// handle of the test's own kept alive across the tile would force the very detach being tested for.
	const uchar *before = grid.surfaceFor(SENDER, STREAM).constBits();

	grid.onVideoUnitReceived(SENDER, STREAM, 1, false, 32, 0, encoded);
	waitForAsyncDecode();

	const uchar *after = grid.surfaceFor(SENDER, STREAM).constBits();

	QVERIFY2(before == after, "the canvas was deep-copied by a tile arriving while fullscreen");

	grid.clearFocusedTile();
	QVERIFY(!grid.hasFocusedTile());
}
