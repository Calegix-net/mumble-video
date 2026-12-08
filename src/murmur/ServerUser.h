// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#ifndef MUMBLE_MURMUR_SERVERUSER_H_
#define MUMBLE_MURMUR_SERVERUSER_H_

#include <QtCore/QtGlobal>

#ifdef Q_OS_WIN
#	include "win.h"
#endif

#include "ClientType.h"
#include "Connection.h"
#include "HostAddress.h"
#include "ServerUserInfo.h"
#include "Timer.h"

#include <QtCore/QElapsedTimer>
#include <QtCore/QStringList>

#ifdef Q_OS_WIN
#	include <winsock2.h>
#else
#	include <sys/socket.h>
#endif

#include <atomic>
#include <map>
#include <vector>

// Unfortunately, this needs to be "large enough" to hold
// enough frames to account for both short-term and
// long-term "maladjustments".

#define N_BANDWIDTH_SLOTS 360

struct BandwidthRecord {
	int iRecNum;
	int iSum;
	Timer tFirst;
	Timer tIdleControl;
	unsigned short a_iBW[N_BANDWIDTH_SLOTS];
	Timer a_qtWhen[N_BANDWIDTH_SLOTS];
	mutable QMutex qmMutex;

	BandwidthRecord();
	bool addFrame(int size, int maxpersec);
	int onlineSeconds() const;
	int idleSeconds() const;
	void resetIdleSeconds();
	int bandwidth() const;
};

struct WhisperTarget {
	struct Channel {
		unsigned int id;
		bool includeChildren;
		bool includeLinks;
		QString targetGroup;
	};

	std::vector< unsigned int > sessions;
	std::vector< WhisperTarget::Channel > channels;
};

class ServerUser;

struct WhisperTargetCache {
	QSet< ServerUser * > channelTargets;
	QSet< ServerUser * > directTargets;
	QHash< ServerUser *, VolumeAdjustment > listeningTargets;
};

class Server;

/// A simple implementation for rate-limiting.
/// See https://en.wikipedia.org/wiki/Leaky_bucket
class LeakyBucket {
private:
	/// The amount of tokens that are drained per second.
	/// (The size of the whole in the bucket)
	unsigned int m_tokensPerSec;
	/// The maximum amount of tokens that may be encountered.
	/// (The capacity of the bucket)
	unsigned int m_maxTokens;
	/// The amount of tokens currently stored
	/// (The amount of whatever currently is in the bucket)
	long m_currentTokens;
	/// A timer that is used to measure time intervals. It is essential
	/// that this timer uses a monotonic clock (which is why QElapsedTimer is
	/// used instead of QTime or QDateTime).
	QElapsedTimer m_timer;

public:
	/// @param tokens The amount of tokens that should be added.
	/// @returns Whether adding this amount of tokens triggers rate
	/// 	limiting (true means the corresponding packet has to be
	/// 	discared and false means the packet may be processed)
	bool ratelimit(int tokens);

	LeakyBucket(unsigned int tokensPerSec, unsigned int maxTokens);
};

class ServerUser : public Connection, public ServerUserInfo {
private:
	Q_OBJECT
	Q_DISABLE_COPY(ServerUser)
protected:
	Server *s;

public:
	enum State { Rejected, Connected, Authenticating, Authenticated };
	std::atomic< State > sState;
	std::atomic< bool > was_authenticated = false;
	ClientType m_clientType;
	operator QString() const;

	float dUDPPingAvg, dUDPPingVar;
	float dTCPPingAvg, dTCPPingVar;
	quint32 uiUDPPackets, uiTCPPackets;

	HostAddress haAddress;

	/// Holds whether the user is using TCP
	/// or UDP for voice packets.
	///
	/// If the flag is 0, the user is using
	/// TCP.
	///
	/// If the flag is 1, the user is using
	/// UDP.
	QAtomicInt aiUdpFlag;

	/// Whether this user speaks video, as negotiated in Authenticate (see Feature in Mumble.proto). Decides
	/// both whether it is told about video at all and how its UDP datagrams are framed: with a channel
	/// byte in front if set, plain as for any stock Mumble client if not. Set once, before the user can
	/// send or receive anything on UDP; read by the UDP thread, hence atomic.
	std::atomic< bool > m_videoCapable{ false };

	QList< int > qlCodecs;
	bool bOpus;

	QStringList qslAccessTokens;

	QMap< int, WhisperTarget > qmTargets;
	QMap< int, WhisperTargetCache > qmTargetCache;
	QMap< QString, QString > qmWhisperRedirect;

	LeakyBucket leakyBucket;
	LeakyBucket m_pluginMessageBucket;
	/// Video share-state and subscribe/keyframe messages - see Meta::iVideoMessageLimit.
	LeakyBucket m_videoControlBucket;
	/// Genuine stream starts: a stream id this user has not got announced. Kept apart from
	/// m_videoControlBucket, which a heavy watcher's subscribe and keyframe traffic spends, so that watching
	/// can never stop someone sharing. See Server::msgVideoState.
	LeakyBucket m_videoStartBucket;
	/// How many starts may come at once, and how many a second after that. Far more than anyone toggling a
	/// camera or a screen share needs; a reconnect re-announces at most VideoRouter::MAX_STREAMS_PER_SENDER.
	static constexpr unsigned int VIDEO_START_BURST       = 16;
	static constexpr unsigned int VIDEO_STARTS_PER_SECOND = 2;
	/// Video permission denials written to the log. Every denial is still answered; only the log line is
	/// rationed, because for video a client can earn one with every message. See Server::denyVideoPermission.
	LeakyBucket m_videoDenialLogBucket;
	/// Set by the UDP thread once this user's outgoing video sequence passes Server::iVideoRekeySequence, and
	/// cleared on the main thread once fresh keys are sent, so that the renewal is asked for once rather than
	/// on every datagram until it happens. See Server::renewMediaKeys.
	std::atomic< bool > m_mediaKeyRenewalPending{ false };

	int iLastPermissionCheck;
	QMap< int, unsigned int > qmPermissionSent;
#ifdef Q_OS_UNIX
	int sUdpSocket;
#else
	SOCKET sUdpSocket;
#endif
	BandwidthRecord bwr;
	/// Per-video-stream bandwidth meters, keyed by stream id. One leaky bucket each, so a keyframe's burst
	/// of back-to-back fragments passes while the sustained rate is held under the server's per-stream
	/// ceiling (Meta::iVideoBandwidth). A plain sliding-sample average like bwr above would throttle every
	/// keyframe, since unlike paced voice frames a video frame's fragments all arrive at once. Created
	/// lazily by Server::relayVideo on the UDP thread and erased when the stream ends; the read/write-lock
	/// discipline that makes that safe is documented at the relayVideo call site. Empty for a non-sender.
	std::map< unsigned int, LeakyBucket > m_videoStreamBandwidth;
	struct sockaddr_storage saiUdpAddress;
	struct sockaddr_storage saiTcpLocalAddress;
	ServerUser(Server *parent, QSslSocket *socket);

	void rejectConnection(bool forceDisconnect = false);
};

#endif
