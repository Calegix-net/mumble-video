// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#include "VideoRouter.h"

#include <QObject>
#include <QtTest>

#include <cstdint>
#include <set>
#include <vector>

namespace {

/// Stands in for the server's ACL lookups. Permissions are mutable so the tests can revoke them
/// mid-stream, which is the case that matters: Mumble's ACLs are editable at runtime and users move
/// between channels, so an authorisation is only ever true "as of now".
struct FakePermissions {
	std::set< std::uint32_t > mayShare;
	std::set< std::pair< std::uint32_t, std::uint32_t > > mayWatch;

	bool canSend(std::uint32_t sender) const { return mayShare.count(sender) > 0; }

	bool canReceive(std::uint32_t subscriber, std::uint32_t sender) const {
		return mayWatch.count({ subscriber, sender }) > 0;
	}
};

} // namespace

class TestVideoRouter : public QObject {
	Q_OBJECT
private slots:
	void sharingRequiresPermission();
	void subscribingRequiresPermission();
	void cannotSubscribeToAStreamThatDoesNotExist();
	void cannotSubscribeToYourself();
	void deliveryRechecksPermissionEveryTime();
	void revokingTheSendersRightStopsTheStream();
	void revalidateReportsWhatItDropped();
	void revalidateReportsTheStreamsItEnded();
	void endingAStreamDropsItsSubscribers();
	void removingAUserCleansUpBothRoles();
	void streamsPerSenderAreCapped();
	void subscriptionsPerUserAreCapped();
	void unsubscribingIsIdempotent();
	void staleStreamsIgnoresAStreamWithNoSubscribers();
	void staleStreamsIgnoresAStreamWithNoBaselineYet();
	void staleStreamsFlagsAWatchedStreamThatWentQuiet();
	void noteRelayedIsIgnoredForAStreamThatDoesNotExist();
	void keyframeRequestsAreLimitedPerStream();
	void keyframeRequestsNeedASubscription();
	void keyframeRequestSlotEndsWithTheStream();
	void anUnsubscribeIsAcceptedForAnyStream();
	void feedbackTimesEndWithTheStream();
};

#define ROUTER(perms)                                                                                 \
	VideoRouter router([&perms](std::uint32_t s, std::uint32_t d) { return perms.canReceive(s, d); }, \
					   [&perms](std::uint32_t s) { return perms.canSend(s); })

void TestVideoRouter::sharingRequiresPermission() {
	FakePermissions perms;
	ROUTER(perms);

	// A user with no ShareVideo permission cannot open a stream at all.
	QVERIFY(!router.announceStream(1, 0, true));
	QVERIFY(!router.hasStream(1, 0));

	perms.mayShare.insert(1);

	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.hasStream(1, 0));
}

void TestVideoRouter::subscribingRequiresPermission() {
	FakePermissions perms;
	perms.mayShare.insert(1);

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));

	// The attack this exists to stop: every client knows every session id from the user list, including
	// for channels it cannot enter. Knowing the id must not be enough.
	QVERIFY(!router.subscribe(2, 1, 0, true));
	QVERIFY(router.subscribersOf(1, 0).empty());

	perms.mayWatch.insert({ 2, 1 });

	QVERIFY(router.subscribe(2, 1, 0, true));
	QCOMPARE(router.subscribersOf(1, 0), std::vector< std::uint32_t >{ 2 });
}

void TestVideoRouter::cannotSubscribeToAStreamThatDoesNotExist() {
	FakePermissions perms;
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);

	// Refused rather than remembered. A pre-subscription would mean a client automatically receives a
	// stream the moment someone starts sharing, without a permission check at that later moment.
	QVERIFY(!router.subscribe(2, 1, 0, true));
	QCOMPARE(router.subscriptionCount(), static_cast< std::size_t >(0));
}

void TestVideoRouter::cannotSubscribeToYourself() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 1, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));

	QVERIFY(!router.subscribe(1, 1, 0, true));
}

void TestVideoRouter::deliveryRechecksPermissionEveryTime() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));

	QCOMPARE(router.subscribersOf(1, 0).size(), static_cast< std::size_t >(1));

	// The subscriber loses access -- moved channel, or an operator changed the ACL. The next packet must
	// not reach them, without anyone having to remember to tidy the subscription up first.
	perms.mayWatch.clear();

	QVERIFY(router.subscribersOf(1, 0).empty());

	// And it comes back if access is restored, since nothing was destroyed.
	perms.mayWatch.insert({ 2, 1 });
	QCOMPARE(router.subscribersOf(1, 0).size(), static_cast< std::size_t >(1));
}

void TestVideoRouter::revokingTheSendersRightStopsTheStream() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });
	perms.mayWatch.insert({ 3, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));
	QVERIFY(router.subscribe(3, 1, 0, true));

	QCOMPARE(router.subscribersOf(1, 0).size(), static_cast< std::size_t >(2));

	// Taking ShareVideo away must stop the stream immediately, not merely prevent a new one.
	perms.mayShare.clear();

	QVERIFY(router.subscribersOf(1, 0).empty());
}

void TestVideoRouter::revalidateReportsWhatItDropped() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });
	perms.mayWatch.insert({ 3, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));
	QVERIFY(router.subscribe(3, 1, 0, true));

	perms.mayWatch.erase({ 3, 1 });

	const std::vector< VideoRouter::DroppedSubscription > dropped = router.revalidate();

	// Reported rather than silently discarded, so the client can be told its subscription ended instead
	// of being left wondering why the picture froze.
	QCOMPARE(dropped.size(), static_cast< std::size_t >(1));
	QCOMPARE(dropped[0].subscriber, 3u);
	QCOMPARE(dropped[0].sender, 1u);

	QCOMPARE(router.subscriptionCount(), static_cast< std::size_t >(1));
	QCOMPARE(router.subscribersOf(1, 0), std::vector< std::uint32_t >{ 2 });

	// A second pass has nothing left to do.
	QVERIFY(router.revalidate().empty());
}

void TestVideoRouter::revalidateReportsTheStreamsItEnded() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayShare.insert(4);
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.announceStream(1, 7, true));
	QVERIFY(router.announceStream(4, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));

	perms.mayShare.erase(1);

	std::vector< VideoRouter::StreamKey > ended;
	const std::vector< VideoRouter::DroppedSubscription > dropped = router.revalidate(&ended);

	// Both of sender 1's streams, watched or not, so that the server can forget its own record of them too;
	// sender 4 keeps its stream.
	QCOMPARE(ended.size(), static_cast< std::size_t >(2));
	QCOMPARE(ended[0].sender, 1u);
	QCOMPARE(ended[0].streamID, 0u);
	QCOMPARE(ended[1].sender, 1u);
	QCOMPARE(ended[1].streamID, 7u);
	QCOMPARE(dropped.size(), static_cast< std::size_t >(1));
	QVERIFY(!router.hasStream(1, 0));
	QVERIFY(!router.hasStream(1, 7));
	QVERIFY(router.hasStream(4, 0));

	// The sender's limit counts from nothing again once the right is back. That is why the server has to
	// forget the ended streams as well: otherwise their announcements stay beside a full set of new ones.
	perms.mayShare.insert(1);
	for (std::uint32_t id = 100; id < 100 + VideoRouter::MAX_STREAMS_PER_SENDER; ++id) {
		QVERIFY(router.announceStream(1, id, true));
	}

	ended.clear();
	QVERIFY(router.revalidate(&ended).empty());
	QVERIFY(ended.empty());
}

void TestVideoRouter::endingAStreamDropsItsSubscribers() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));

	QVERIFY(router.announceStream(1, 0, false));

	QVERIFY(!router.hasStream(1, 0));
	QCOMPARE(router.subscriptionCount(), static_cast< std::size_t >(0));

	// Ending an unknown stream is tolerated rather than treated as an error.
	QVERIFY(router.announceStream(1, 99, false));
}

void TestVideoRouter::removingAUserCleansUpBothRoles() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayShare.insert(2);
	perms.mayWatch.insert({ 2, 1 });
	perms.mayWatch.insert({ 1, 2 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.announceStream(2, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));
	QVERIFY(router.subscribe(1, 2, 0, true));

	QCOMPARE(router.streamCount(), static_cast< std::size_t >(2));
	QCOMPARE(router.subscriptionCount(), static_cast< std::size_t >(2));

	// User 2 disconnects. Their own stream goes, and so does their subscription to user 1.
	router.removeUser(2);

	QCOMPARE(router.streamCount(), static_cast< std::size_t >(1));
	QCOMPARE(router.subscriptionCount(), static_cast< std::size_t >(0));
	QVERIFY(router.hasStream(1, 0));
	QVERIFY(router.subscribersOf(1, 0).empty());
}

void TestVideoRouter::streamsPerSenderAreCapped() {
	FakePermissions perms;
	perms.mayShare.insert(1);

	ROUTER(perms);

	for (std::uint32_t i = 0; i < VideoRouter::MAX_STREAMS_PER_SENDER; ++i) {
		QVERIFY(router.announceStream(1, i, true));
	}

	// Announcing streams is cheap for a client and costs the server memory, so it is bounded.
	QVERIFY(!router.announceStream(1, 999, true));
	QCOMPARE(router.streamCount(), VideoRouter::MAX_STREAMS_PER_SENDER);

	// Re-announcing an existing stream is an update, not a new stream, so it stays allowed.
	QVERIFY(router.announceStream(1, 0, true));
}

void TestVideoRouter::subscriptionsPerUserAreCapped() {
	FakePermissions perms;

	ROUTER(perms);

	for (std::uint32_t sender = 100; sender < 100 + VideoRouter::MAX_SUBSCRIPTIONS_PER_USER + 5; ++sender) {
		perms.mayShare.insert(sender);
		perms.mayWatch.insert({ 1, sender });
		QVERIFY(router.announceStream(sender, 0, true));
	}

	std::size_t accepted = 0;

	for (std::uint32_t sender = 100; sender < 100 + VideoRouter::MAX_SUBSCRIPTIONS_PER_USER + 5; ++sender) {
		if (router.subscribe(1, sender, 0, true)) {
			accepted++;
		}
	}

	QCOMPARE(accepted, VideoRouter::MAX_SUBSCRIPTIONS_PER_USER);
}

void TestVideoRouter::unsubscribingIsIdempotent() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));

	QVERIFY(router.subscribe(2, 1, 0, false));
	QVERIFY(router.subscribe(2, 1, 0, false));

	QCOMPARE(router.subscriptionCount(), static_cast< std::size_t >(0));

	// Unsubscribing does not need permission: a user who has just lost access must still be able to
	// tidy up, and refusing would strand the subscription.
	perms.mayWatch.clear();
	QVERIFY(router.subscribe(2, 1, 0, false));
}

// Regression coverage for a real report: a sender's client crashing left their video frozen on every
// viewer's screen indefinitely, because nothing server-side notices a sender go quiet unless its whole
// connection does - a hung encoder on an otherwise-healthy connection is invisible to a connection-level
// timeout. staleStreams() is the router's half of the fix: judging a stream's own liveness independently
// of the connection it rides on.

void TestVideoRouter::staleStreamsIgnoresAStreamWithNoSubscribers() {
	FakePermissions perms;
	perms.mayShare.insert(1);

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));

	// Unwatched is a normal, indefinitely-lasting state (see m_streams's own comment) - never stale no
	// matter how far "now" is pushed out, since nothing was ever supposed to be flowing.
	QVERIFY(router.staleStreams(1'000'000, 1'000).empty());
}

void TestVideoRouter::staleStreamsIgnoresAStreamWithNoBaselineYet() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));

	// Has a subscriber, but the owner has not called noteRelayed() for it yet (the caller is expected to
	// do so right after a subscribe succeeds - this test deliberately skips that, to prove the router
	// itself does not assume it happened). Nothing to judge staleness against yet, so it must not be
	// reported no matter how far "now" is pushed out either.
	QVERIFY(router.staleStreams(1'000'000, 1'000).empty());
}

void TestVideoRouter::staleStreamsFlagsAWatchedStreamThatWentQuiet() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));

	router.noteRelayed(1, 0, 1000);

	// Well inside the timeout - not stale yet.
	QVERIFY(router.staleStreams(1500, 1000).empty());

	// Past it.
	const std::vector< VideoRouter::StreamKey > stale = router.staleStreams(3000, 1000);
	QCOMPARE(stale.size(), static_cast< std::size_t >(1));
	QCOMPARE(stale[0].sender, 1u);
	QCOMPARE(stale[0].streamID, 0u);

	// A fresh unit puts it back to healthy immediately - staleness is judged against the most recent
	// activity, not anything cumulative.
	router.noteRelayed(1, 0, 2900);
	QVERIFY(router.staleStreams(3000, 1000).empty());
}

void TestVideoRouter::noteRelayedIsIgnoredForAStreamThatDoesNotExist() {
	FakePermissions perms;
	ROUTER(perms);

	// Nothing to crash or misbehave on - a unit racing against the very stream it belongs to having just
	// ended is an ordinary occurrence, not a bug.
	router.noteRelayed(1, 0, 1000);
	QVERIFY(router.staleStreams(1'000'000, 1'000).empty());
}

void TestVideoRouter::keyframeRequestsAreLimitedPerStream() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });
	perms.mayWatch.insert({ 3, 1 });

	ROUTER(perms);
	// A screen (stream 0) and its audio (stream 1), as a share announces them.
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.announceStream(1, 1, true));
	QVERIFY(router.subscribe(2, 1, 0, true));
	QVERIFY(router.subscribe(2, 1, 1, true));
	QVERIFY(router.subscribe(3, 1, 0, true));

	QVERIFY(router.admitKeyframeRequest(2, 1, 0, 10'000));

	// The sender's other stream has a slot of its own. When the two shared one, asking for the picture
	// swallowed the request for the audio, and the other way round.
	QVERIFY(router.admitKeyframeRequest(2, 1, 1, 10'000));

	// A second subscriber to the same stream inside the interval costs the sender nothing more.
	QVERIFY(!router.admitKeyframeRequest(3, 1, 0, 10'000 + VideoRouter::KEYFRAME_REQUEST_INTERVAL_MSEC - 1));

	QVERIFY(router.admitKeyframeRequest(3, 1, 0, 10'000 + VideoRouter::KEYFRAME_REQUEST_INTERVAL_MSEC));
}

void TestVideoRouter::keyframeRequestsNeedASubscription() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));

	// Not subscribed, and a stream that does not exist.
	QVERIFY(!router.admitKeyframeRequest(2, 1, 0, 0));
	QVERIFY(!router.admitKeyframeRequest(2, 1, 7, 0));

	// Becoming subscribed: subscribe() has applied the message before the request is judged.
	QVERIFY(router.subscribe(2, 1, 0, true));
	QVERIFY(router.admitKeyframeRequest(2, 1, 0, 0));

	// The bug: subscribe = false with request_keyframe = true still reached the sender. Spaced well past
	// the interval, so only the missing subscription can be what refuses it.
	QVERIFY(router.subscribe(2, 1, 0, false));
	QVERIFY(!router.admitKeyframeRequest(2, 1, 0, 60'000));

	// A subscription that is no longer permitted asks for nothing either.
	QVERIFY(router.subscribe(2, 1, 0, true));
	perms.mayWatch.clear();
	QVERIFY(!router.admitKeyframeRequest(2, 1, 0, 120'000));

	// Nor does a refused request use up the stream's slot for a subscriber who is entitled to one.
	perms.mayWatch.insert({ 2, 1 });
	QVERIFY(router.admitKeyframeRequest(2, 1, 0, 120'000));
}

void TestVideoRouter::keyframeRequestSlotEndsWithTheStream() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));
	QVERIFY(router.admitKeyframeRequest(2, 1, 0, 0));

	// Ended and announced again under the same id - a sender stopping and restarting - is a new stream
	// whose first viewer needs a keyframe now, not after the old stream's interval runs out.
	QVERIFY(router.announceStream(1, 0, false));
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));
	QVERIFY(router.admitKeyframeRequest(2, 1, 0, 1));
}

void TestVideoRouter::anUnsubscribeIsAcceptedForAnyStream() {
	FakePermissions perms;
	perms.mayShare.insert(1);

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));

	// User 9 may not watch user 1. Withdrawing from a stream user 1 has, from one they do not have and from a
	// user who has none must all get the same answer. When only the first was accepted, the answer told anyone
	// which streams a user was sharing, in channels they could not enter.
	QVERIFY(router.subscribe(9, 1, 0, false));
	QVERIFY(router.subscribe(9, 1, 77, false));
	QVERIFY(router.subscribe(9, 5, 0, false));

	// And nothing was made on the way.
	QCOMPARE(router.streamCount(), static_cast< std::size_t >(1));
	QCOMPARE(router.subscriptionCount(), static_cast< std::size_t >(0));
	QVERIFY(!router.hasStream(1, 77));
}

void TestVideoRouter::feedbackTimesEndWithTheStream() {
	FakePermissions perms;
	perms.mayShare.insert(1);
	perms.mayWatch.insert({ 2, 1 });

	ROUTER(perms);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));

	QVERIFY(router.admitFeedbackRelay(2, 1, 0, 1000));
	QVERIFY(!router.admitFeedbackRelay(2, 1, 0, 1100));

	// Ended and started again under the same id is a new stream, and its first report goes through. The old
	// stream's time used to stay until one of the two users left the server, one for each viewer of each
	// stream, so a sharer who kept restarting left a trail of them.
	QVERIFY(router.announceStream(1, 0, false));
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));
	QVERIFY(router.admitFeedbackRelay(2, 1, 0, 1200));
	QVERIFY(!router.admitFeedbackRelay(2, 1, 0, 1300));

	// The same when the stream ends because the sender lost the right to share.
	perms.mayShare.clear();
	router.revalidate();
	perms.mayShare.insert(1);
	QVERIFY(router.announceStream(1, 0, true));
	QVERIFY(router.subscribe(2, 1, 0, true));
	QVERIFY(router.admitFeedbackRelay(2, 1, 0, 1400));
}

QTEST_MAIN(TestVideoRouter)
#include "TestVideoRouter.moc"
