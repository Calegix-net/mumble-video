// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#include "VideoRouter.h"

#include <iterator>
#include <tuple>
#include <utility>

bool VideoRouter::StreamKey::operator<(const StreamKey &other) const {
	return std::tie(sender, streamID) < std::tie(other.sender, other.streamID);
}

VideoRouter::VideoRouter(ReceiveAuthorizer mayReceive, SendAuthorizer maySend)
	: m_mayReceive(std::move(mayReceive)), m_maySend(std::move(maySend)) {
}

bool VideoRouter::hasStream(std::uint32_t sender, std::uint32_t streamID) const {
	return m_streams.find(StreamKey{ sender, streamID }) != m_streams.end();
}

std::size_t VideoRouter::streamCount() const {
	return m_streams.size();
}

std::size_t VideoRouter::subscriptionCount() const {
	std::size_t count = 0;

	for (const auto &entry : m_streams) {
		count += entry.second.size();
	}

	return count;
}

bool VideoRouter::announceStream(std::uint32_t sender, std::uint32_t streamID, bool active) {
	const StreamKey key{ sender, streamID };

	if (!active) {
		const auto it = m_streams.find(key);

		if (it == m_streams.end()) {
			// Ending a stream that was never announced is not an error; a client that reconnects and
			// tidies up should not be punished for it.
			return true;
		}

		for (std::uint32_t subscriber : it->second) {
			forgetSubscription(subscriber, key);
		}

		m_streams.erase(it);
		forgetStreamTimes(key);

		return true;
	}

	if (!m_maySend(sender)) {
		return false;
	}

	if (m_streams.find(key) != m_streams.end()) {
		// Re-announcing an existing stream is how a sender updates its parameters. Subscribers are kept.
		return true;
	}

	// Counted before inserting, so the limit is on what the sender ends up holding.
	std::size_t owned = 0;

	for (const auto &entry : m_streams) {
		if (entry.first.sender == sender) {
			owned++;
		}
	}

	if (owned >= MAX_STREAMS_PER_SENDER) {
		return false;
	}

	m_streams.emplace(key, std::set< std::uint32_t >());

	return true;
}

bool VideoRouter::subscribe(std::uint32_t subscriber, std::uint32_t sender, std::uint32_t streamID, bool subscribing) {
	const StreamKey key{ sender, streamID };

	const auto streamIt = m_streams.find(key);

	if (!subscribing) {
		// Always accepted, whether or not the stream exists and whether or not the subscriber may see it. It
		// used to be refused for a stream that did not exist and accepted for one that did, before any
		// permission check, so anyone could ask about any user and learn whether they were sharing, and on
		// which stream ids, from a channel they could not enter. Withdrawing a subscription that is not there
		// costs nothing; a client tidying up after a stream that has just ended does it all the time.
		if (streamIt != m_streams.end()) {
			streamIt->second.erase(subscriber);
		}

		forgetSubscription(subscriber, key);

		return true;
	}

	if (streamIt == m_streams.end()) {
		return false;
	}

	// Subscribing to yourself would make the server echo a client's own camera back to it, wasting
	// exactly the bandwidth this whole mechanism exists to save.
	if (subscriber == sender) {
		return false;
	}

	if (!m_mayReceive(subscriber, sender)) {
		return false;
	}

	if (streamIt->second.find(subscriber) != streamIt->second.end()) {
		return true;
	}

	auto &owned = m_subscriptions[subscriber];

	if (owned.size() >= MAX_SUBSCRIPTIONS_PER_USER) {
		if (owned.empty()) {
			m_subscriptions.erase(subscriber);
		}

		return false;
	}

	owned.insert(key);
	streamIt->second.insert(subscriber);

	return true;
}

std::vector< std::uint32_t > VideoRouter::subscribersOf(std::uint32_t sender, std::uint32_t streamID) const {
	std::vector< std::uint32_t > recipients;

	const auto it = m_streams.find(StreamKey{ sender, streamID });

	if (it == m_streams.end()) {
		return recipients;
	}

	// The sender's own permission is checked too: revoking someone's right to share must stop their
	// stream immediately, not merely prevent them announcing a new one.
	if (!m_maySend(sender)) {
		return recipients;
	}

	recipients.reserve(it->second.size());

	for (std::uint32_t subscriber : it->second) {
		if (m_mayReceive(subscriber, sender)) {
			recipients.push_back(subscriber);
		}
	}

	return recipients;
}

std::vector< VideoRouter::DroppedSubscription > VideoRouter::revalidate(std::vector< StreamKey > *endedStreams) {
	std::vector< DroppedSubscription > dropped;

	for (auto streamIt = m_streams.begin(); streamIt != m_streams.end();) {
		const StreamKey key = streamIt->first;

		if (!m_maySend(key.sender)) {
			if (endedStreams) {
				endedStreams->push_back(key);
			}

			for (std::uint32_t subscriber : streamIt->second) {
				dropped.push_back(DroppedSubscription{ subscriber, key.sender, key.streamID });
				forgetSubscription(subscriber, key);
			}

			forgetStreamTimes(key);
			streamIt = m_streams.erase(streamIt);

			continue;
		}

		for (auto subscriberIt = streamIt->second.begin(); subscriberIt != streamIt->second.end();) {
			if (m_mayReceive(*subscriberIt, key.sender)) {
				++subscriberIt;

				continue;
			}

			dropped.push_back(DroppedSubscription{ *subscriberIt, key.sender, key.streamID });
			forgetSubscription(*subscriberIt, key);

			subscriberIt = streamIt->second.erase(subscriberIt);
		}

		++streamIt;
	}

	return dropped;
}

void VideoRouter::removeUser(std::uint32_t session) {
	// As a subscriber: drop them from every stream they were watching, using the reverse index rather
	// than walking all streams.
	const auto subIt = m_subscriptions.find(session);

	if (subIt != m_subscriptions.end()) {
		for (const StreamKey &key : subIt->second) {
			const auto streamIt = m_streams.find(key);

			if (streamIt != m_streams.end()) {
				streamIt->second.erase(session);
			}
		}

		m_subscriptions.erase(subIt);
	}

	// As a sender: end every stream they own, which also detaches their subscribers.
	for (auto it = m_streams.begin(); it != m_streams.end();) {
		if (it->first.sender != session) {
			++it;

			continue;
		}

		const StreamKey key = it->first;

		for (std::uint32_t subscriber : it->second) {
			forgetSubscription(subscriber, key);
		}

		forgetStreamTimes(key);
		it = m_streams.erase(it);
	}

	// Drop feedback-relay timestamps this user appears in, as reporter or as sender.
	for (auto fbIt = m_lastFeedbackRelayMsec.begin(); fbIt != m_lastFeedbackRelayMsec.end();) {
		fbIt = (std::get< 0 >(fbIt->first) == session || std::get< 1 >(fbIt->first) == session)
				   ? m_lastFeedbackRelayMsec.erase(fbIt)
				   : std::next(fbIt);
	}
}

void VideoRouter::forgetSubscription(std::uint32_t subscriber, const StreamKey &key) {
	const auto subIt = m_subscriptions.find(subscriber);

	if (subIt == m_subscriptions.end()) {
		return;
	}

	subIt->second.erase(key);

	if (subIt->second.empty()) {
		m_subscriptions.erase(subIt);
	}
}

void VideoRouter::forgetStreamTimes(const StreamKey &key) {
	m_lastRelayedMsec.erase(key);
	m_lastKeyframeRequestMsec.erase(key);

	// Feedback timestamps are kept per reporter, so a stream has one for everyone who ever reported on it,
	// not only its subscribers now. They used to stay until one of the two users left the server, so a sharer
	// who kept restarting their stream left one behind per viewer per stream. Keyed by reporter first, so this
	// is a walk; it runs only when a stream ends.
	for (auto it = m_lastFeedbackRelayMsec.begin(); it != m_lastFeedbackRelayMsec.end();) {
		it = (std::get< 1 >(it->first) == key.sender && std::get< 2 >(it->first) == key.streamID)
				 ? m_lastFeedbackRelayMsec.erase(it)
				 : std::next(it);
	}
}

void VideoRouter::noteRelayed(std::uint32_t sender, std::uint32_t streamID, std::int64_t nowMsec) {
	const StreamKey key{ sender, streamID };

	if (m_streams.find(key) == m_streams.end()) {
		return;
	}

	m_lastRelayedMsec[key] = nowMsec;
}

bool VideoRouter::admitKeyframeRequest(std::uint32_t requester, std::uint32_t sender, std::uint32_t streamID,
									   std::int64_t nowMsec) {
	const StreamKey key{ sender, streamID };

	const auto streamIt = m_streams.find(key);

	if (streamIt == m_streams.end() || streamIt->second.find(requester) == streamIt->second.end()) {
		return false;
	}

	// Re-checked for the same reason subscribersOf() re-checks: a subscription that is no longer permitted
	// receives nothing, so it has nothing to ask a keyframe for either.
	if (!m_maySend(sender) || !m_mayReceive(requester, sender)) {
		return false;
	}

	const auto lastIt = m_lastKeyframeRequestMsec.find(key);

	if (lastIt != m_lastKeyframeRequestMsec.end() && nowMsec - lastIt->second < KEYFRAME_REQUEST_INTERVAL_MSEC) {
		return false;
	}

	m_lastKeyframeRequestMsec[key] = nowMsec;

	return true;
}

bool VideoRouter::admitFeedbackRelay(std::uint32_t reporter, std::uint32_t sender, std::uint32_t streamID,
									 std::int64_t nowMsec) {
	const StreamKey key{ sender, streamID };

	const auto streamIt = m_streams.find(key);

	// Only an actual subscriber of this stream may report feedback for it, re-checked for permission the
	// same way admitKeyframeRequest() does: feedback is a channel to the sender, and an outsider must not
	// have one.
	if (streamIt == m_streams.end() || streamIt->second.find(reporter) == streamIt->second.end()) {
		return false;
	}
	if (!m_maySend(sender) || !m_mayReceive(reporter, sender)) {
		return false;
	}

	const auto tupleKey = std::make_tuple(reporter, sender, streamID);
	const auto lastIt   = m_lastFeedbackRelayMsec.find(tupleKey);

	if (lastIt != m_lastFeedbackRelayMsec.end() && nowMsec - lastIt->second < FEEDBACK_RELAY_INTERVAL_MSEC) {
		return false;
	}

	m_lastFeedbackRelayMsec[tupleKey] = nowMsec;

	return true;
}

std::vector< VideoRouter::StreamKey > VideoRouter::staleStreams(std::int64_t nowMsec, std::int64_t timeoutMsec) const {
	std::vector< StreamKey > stale;

	for (const auto &entry : m_streams) {
		if (entry.second.empty()) {
			// Unwatched is a normal, indefinitely-lasting state - see m_streams's own comment - not
			// evidence of anything wrong.
			continue;
		}

		const auto lastIt = m_lastRelayedMsec.find(entry.first);

		if (lastIt == m_lastRelayedMsec.end()) {
			// Has a subscriber but noteRelayed() has never once been called for it - the caller has not
			// yet had a chance to establish a baseline (a subscribe this same tick, say). Nothing to judge
			// staleness against yet, so nothing to report; the next call, once a baseline exists, will.
			continue;
		}

		if (nowMsec - lastIt->second > timeoutMsec) {
			stale.push_back(entry.first);
		}
	}

	return stale;
}
