// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#ifndef MUMBLE_MUMBLE_SERVERHANDLER_H_
#define MUMBLE_MUMBLE_SERVERHANDLER_H_

#include <QtCore/QtGlobal>

#ifdef Q_OS_WIN
#	include "win.h"
#endif

#ifndef Q_MOC_RUN
#	include <boost/accumulators/accumulators.hpp>
#	include <boost/accumulators/statistics/mean.hpp>
#	include <boost/accumulators/statistics/stats.hpp>
#	include <boost/accumulators/statistics/variance.hpp>
#endif

#include <QtCore/QEvent>
#include <QtCore/QMutex>
#include <QtCore/QObject>
#include <QtCore/QStringList>
#include <QtCore/QThread>
#include <QtCore/QTimer>
#include <QtNetwork/QHostAddress>
#include <QtNetwork/QSslCipher>
#include <QtNetwork/QSslError>

#define SERVERSEND_EVENT 3501

#include "MediaDemux.h"
#include "Mumble.pb.h"
#include "MumbleProtocol.h"
#include "ServerAddress.h"
#include "Timer.h"
#include "VideoFragmentation.h"
#include "VideoReceiver.h"

#include <atomic>
#include <deque>
#include <map>
#include <memory>
#include <span>
#include <tuple>
#include <vector>

class Connection;
class Database;
class PacketDataStream;
class QUdpSocket;
class QSslSocket;
class VoiceRecorder;

class ServerHandlerMessageEvent : public QEvent {
public:
	Mumble::Protocol::TCPMessageType type;
	QByteArray qbaMsg;
	bool bFlush;
	ServerHandlerMessageEvent(const QByteArray &msg, Mumble::Protocol::TCPMessageType type, bool flush = false);
};

enum class ServerHandlerState {
	Idle,
	DNSQuery,
	DNSResolved,
	DNSFailed,
	AwaitingConnection,
	TLSHandshake,
	ConnectionEstablished,
	Disconnecting,
	ConnectionOver,
	Aborted
};

using ConnectionPtr = std::shared_ptr< Connection >;

class ServerHandler : public QThread {
private:
	Q_OBJECT
	Q_DISABLE_COPY(ServerHandler)

public:
	/// Requested size for the UDP socket's send and receive buffers - see where they are applied in
	/// ServerHandler::serverConnectionConnected(). 4 MB holds a couple of frames' worth of screen-share tiles.
	static constexpr int VIDEO_UDP_BUFFER_BYTES = 4 * 1024 * 1024;

private:

	Database *database;

	static QMutex nextConnectionIDMutex;
	static int nextConnectionID;

	bool isAborted();
	void changeState(ServerHandlerState state);

	ServerHandlerState m_state = ServerHandlerState::Idle;

protected:
	QString qsHostName;
	QString qsUserName;
	QString qsPassword;
	unsigned short usPort;
	unsigned short usResolvedPort;
	bool bUdp;
	bool bStrong;
	int connectionID;
	Mumble::Protocol::UDPPingEncoder< Mumble::Protocol::Role::Client > m_udpPingEncoder;
	Mumble::Protocol::UDPDecoder< Mumble::Protocol::Role::Client > m_udpDecoder;
	Mumble::Protocol::UDPDecoder< Mumble::Protocol::Role::Client > m_tcpTunnelDecoder;

	/// Splits inbound datagrams into the audio and video channels. UDP thread only.
	Mumble::Protocol::MediaDemux m_mediaDemux;

	/// Decrypts and reassembles inbound video, and asks for what stays missing. Its own instance, separate
	/// from anything the TCP tunnel might later use, because the two are driven from different threads.
	Mumble::Protocol::VideoReceiver m_videoReceiver;

	/// Payload bytes of the video units handed to the GUI thread that it has not got to yet. Units are
	/// queued to it as events, and nothing else limits how many wait when it is busy or stuck. Shared
	/// with the events themselves, which can outlive this handler.
	std::shared_ptr< std::atomic< qint64 > > m_queuedVideoBytes = std::make_shared< std::atomic< qint64 > >(0);
	/// Beyond this, units are dropped as if lost on the way. Several seconds of the heaviest stream the
	/// sender side will produce, so not something a GUI thread that is merely busy runs into.
	static constexpr qint64 MAX_QUEUED_VIDEO_BYTES = 64 * 1024 * 1024;
	/// What one queued unit costs beyond its payload - the event, the byte array, the clean-up call - counted
	/// against MAX_QUEUED_VIDEO_BYTES too. Counted by payload alone, units with nothing in them were never
	/// limited at all.
	static constexpr qint64 QUEUED_VIDEO_UNIT_OVERHEAD = 512;

	/// Decrypts and reassembles one inbound video datagram.
	void handleVideoDatagram(std::span< const Mumble::Protocol::byte > datagram);

	/// Fragmenter for the outbound video path. Its own instance, used only from the thread that sends.
	Mumble::Protocol::VideoFragmenter m_videoFragmenter;

	/// What was recently sent, as plaintext fragments per (stream, frame, unit), to answer retransmission
	/// requests (MumbleProto::VideoNack) from. Bounded by VIDEO_RESEND_HISTORY_USEC and _BYTES. Only touched
	/// from the thread that sends video (the GUI thread), as sendVideoUnit() and resendVideoUnits() are.
	struct SentUnitKey {
		std::uint32_t streamID;
		std::uint64_t frameNumber;
		std::uint32_t unitID;
		bool operator<(const SentUnitKey &other) const {
			return std::tie(streamID, frameNumber, unitID) < std::tie(other.streamID, other.frameNumber, other.unitID);
		}
	};
	struct SentUnit {
		std::vector< std::vector< Mumble::Protocol::byte > > fragments;
		std::uint64_t sentUsec = 0;
		std::size_t bytes      = 0;
	};
	std::map< SentUnitKey, SentUnit > m_sentHistory;
	std::deque< SentUnitKey > m_sentOrder;
	std::size_t m_sentHistoryBytes = 0;
	/// What retransmission requests may make this client re-send: per second in all, per requester, and how
	/// often the same unit. Touched only where m_sentHistory is.
	Mumble::Protocol::VideoResendLimiter m_resendLimiter;

	/// Encrypts and sends one plaintext video fragment. False if there is nowhere to send it.
	bool sendVideoPacket(const std::vector< Mumble::Protocol::byte > &packet);

	/// MUMBLE_VIDEO_STATS: retransmission in both directions since the last "VideoNackStats" line. Updated
	/// from the UDP thread (requests sent) and the GUI thread (requests answered), hence atomic.
	struct NackStats {
		bool enabled = false;
		std::atomic< std::uint64_t > requestsSent{ 0 };
		std::atomic< std::uint64_t > unitsRequested{ 0 };
		std::atomic< std::uint64_t > wholeFramesRequested{ 0 };
		std::atomic< std::uint64_t > requestsAnswered{ 0 };
		std::atomic< std::uint64_t > fragmentsResent{ 0 };
		std::atomic< std::uint64_t > unitsNoLongerHeld{ 0 };
		std::atomic< std::uint64_t > resendBudgetHit{ 0 };
		std::atomic< std::uint64_t > lastLogUsec{ 0 };
	} m_nackStats;
	void maybeLogNackStats(std::uint64_t nowUsec);

public:
	/// Fragments one encoded unit and sends it on the video channel. Silently does nothing when there is
	/// no UDP path: video is never tunnelled over TCP, because it would head-of-line block the control
	/// channel and the sender cannot slow down for one recipient.
	void sendVideoUnit(const Mumble::Protocol::VideoUnitHeader &header, const QByteArray &payload);

	/// Answers a retransmission request for one of this client's own streams, from the recent history.
	void resendVideoUnits(const MumbleUDP::VideoNack &request);

	/// Sends a retransmission request on the video channel.
	void sendVideoNack(const MumbleUDP::VideoNack &nack);

	/// Asks the sender of a stream to re-send one whole unit that never arrived (for VP8: a whole frame).
	void requestVideoRetransmission(unsigned int senderSession, unsigned int streamID, quint64 frameNumber);
	/// The given units of a frame, each whole: a frame that spans several units (H.264) and of which these
	/// never arrived. At most MAX_VIDEO_NACK_UNITS are asked for.
	void requestVideoUnitsRetransmission(unsigned int senderSession, unsigned int streamID, quint64 frameNumber,
										 const QList< unsigned int > &unitIDs);

	/// Snapshot of a watched stream's cumulative reassembly loss, for the congestion-control feedback a
	/// viewer reports back to the sender. Thread-safe (the reassembler guards it); callable from the GUI
	/// thread while the network thread writes.
	void videoStreamLoss(unsigned int senderSession, unsigned int streamID,
						 Mumble::Protocol::VideoReassembler::StreamLoss &out) const {
		m_videoReceiver.reassembler().streamLoss(senderSession, streamID, out);
	}

protected:
	/// Flag indicating whether the server we are currently connected to has
	/// finished synchronizing already.
	bool serverSynchronized = false;

#ifdef Q_OS_WIN
	HANDLE hQoS;
	DWORD dwFlowUDP;
#endif

	QHostAddress qhaRemote;
	QHostAddress qhaLocal;
	QUdpSocket *qusUdp;

	void handleVoicePacket(const Mumble::Protocol::AudioData &audioData);

public:
	/// Held for every use of the UDP socket and of the connection's crypt states (csCrypt and videoCrypt):
	/// the audio thread encrypts voice, this handler's thread encrypts pings and decrypts what arrives, the
	/// GUI thread encrypts video, and MainWindow::msgCryptSetup() replaces keys and IVs on the GUI thread
	/// when the server re-keys. Public for that last one.
	QMutex qmUdp;

	Timer tTimestamp;
	int iInFlightTCPPings;
	QTimer *tConnectionTimeoutTimer;
	QList< QSslError > qlErrors;
	QList< QSslCertificate > qscCert;
	QSslCipher qscCipher;
	ConnectionPtr cConnection;
	QByteArray qbaDigest;
	std::shared_ptr< VoiceRecorder > recorder;
	QSslSocket *qtsSock;
	QList< ServerAddress > qlAddresses;
	QHash< ServerAddress, QString > qhHostnames;
	ServerAddress saTargetServer;

	Version::full_t m_version;
	QString qsRelease;
	QString qsOS;
	QString qsOSVersion;

	/**
	 * A flag indicating whether this connection makes use of PFS or not. Note that this flag only has meaning, if the
	 * used version of Qt is >= 5.7.
	 */
	bool connectionUsesPerfectForwardSecrecy = false;

	boost::accumulators::accumulator_set<
		double, boost::accumulators::stats< boost::accumulators::tag::mean, boost::accumulators::tag::variance,
											boost::accumulators::tag::count > >
		accTCP, accUDP, accClean;

	ServerHandler();
	~ServerHandler();
	void setConnectionInfo(const QString &host, unsigned short port, const QString &username, const QString &pw);
	void getConnectionInfo(QString &host, unsigned short &port, QString &username, QString &pw) const;
	bool isStrong() const;
	void customEvent(QEvent *evt) Q_DECL_OVERRIDE;
	int getConnectionID() const;

	void setProtocolVersion(Version::full_t version);

	/// How this connection's UDP datagrams are framed - see Feature in Mumble.proto. Undecided from the
	/// moment of connecting until the server's first ServerConfig says whether it speaks video. Meanwhile
	/// nothing is sent on UDP and voice goes through the TCP tunnel, which needs no framing.
	enum class MediaFraming { Undecided, Plain, ChannelByte };
	void setMediaFraming(MediaFraming framing);

	/// Drops what the video receiver holds for a user who has left: partly reassembled units and loss
	/// counters. Callable from any thread; the receiver is this handler's own, so it is done there.
	void removeVideoSender(unsigned int senderSession);
	MediaFraming mediaFraming() const;

protected:
	/// Set from the GUI thread, read by this handler's own thread and the audio thread.
	std::atomic< MediaFraming > m_mediaFraming{ MediaFraming::Undecided };

public:
	void sendProtoMessage(const ::google::protobuf::Message &msg, Mumble::Protocol::TCPMessageType type);
	void sendMessage(const unsigned char *data, int len, bool force = false);

	/// @returns Whether this handler is currently connected to a server.
	bool isConnected() const;

	/// @returns Whether the server this handler is currently connected to, has finished
	/// 	synchronizing yet.
	bool hasSynchronized() const;

	/// @param synchronized Whether the server has finished synchronization
	void setServerSynchronized(bool synchronized);

#define PROCESS_MUMBLE_TCP_MESSAGE(name, value) \
	void sendMessage(const MumbleProto::name &msg) { sendProtoMessage(msg, Mumble::Protocol::TCPMessageType::name); }
	MUMBLE_ALL_TCP_MESSAGES
#undef PROCESS_MUMBLE_TCP_MESSAGE

	void requestUserStats(unsigned int uiSession, bool statsOnly);
	void joinChannel(unsigned int uiSession, unsigned int channel);
	void joinChannel(unsigned int uiSession, unsigned int channel, const QStringList &temporaryAccessTokens);
	void startListeningToChannel(unsigned int channel);
	void startListeningToChannels(const QList< unsigned int > &channelIDs);
	void stopListeningToChannel(unsigned int channel);
	void stopListeningToChannels(const QList< unsigned int > &channelIDs);
	void createChannel(unsigned int parent_id, const QString &name, const QString &description, unsigned int position,
					   bool temporary, unsigned int maxUsers);
	void requestBanList();
	void requestUserList();
	void requestACL(unsigned int channel);
	void registerUser(unsigned int uiSession);
	void kickUser(unsigned int uiSession, const QString &reason);
	void banUser(unsigned int uiSession, const QString &reason, bool banCertificate, bool banIP);
	void sendUserTextMessage(unsigned int uiSession, const QString &message_);
	void sendChannelTextMessage(unsigned int channel, const QString &message_, bool tree);
	void setUserComment(unsigned int uiSession, const QString &comment);
	void setUserTexture(unsigned int uiSession, const QByteArray &qba);
	void setTokens(const QStringList &tokens);
	void removeChannel(unsigned int channel);
	void addChannelLink(unsigned int channel, unsigned int link);
	void removeChannelLink(unsigned int channel, unsigned int link);
	void requestChannelPermissions(unsigned int channel);
	void setSelfMuteDeafState(bool mute, bool deaf);
	void announceRecordingState(bool recording);

	/// Return connection information as a URL
	QUrl getServerURL(bool withPassword = false) const;

	void disconnect();
	void run() Q_DECL_OVERRIDE;
signals:
	/// One fully reassembled video unit, ready to be decoded and drawn at (x, y) of the sender's frame.
	///
	/// frameNumber and isKeyframe travel with the payload because a VP8 receiver cannot decode safely
	/// without them: an inter-frame whose reference was lost decodes "successfully" into garbage (the
	/// green-frame artifact), so the consumer has to see the gap in frame numbers to know not to feed
	/// the decoder at all until the next keyframe.
	///
	/// captureTimestampUsec is the sender's capture time on its own clock, which a viewer uses to show frames
	/// at the pace they were captured (see VideoGrid::presentFrame()).
	void videoUnitReceived(unsigned int senderSession, unsigned int streamID, quint64 frameNumber, bool isKeyframe,
						   unsigned int x, unsigned int y, const QByteArray &encodedTile, quint64 captureTimestampUsec);

	/// A serialised MumbleUDP::VideoNack the server forwarded: a viewer wants parts of our stream again.
	void videoNackReceived(const QByteArray &serializedNack);

	void error(QAbstractSocket::SocketError, QString reason);
	// This signal is basically the same as disconnected but it will be emitted
	// *right before* disconnected is emitted. Thus this can be used by slots
	// that need to block the disconnected signal from being emitted (using a
	// direct connection) before they're done.
	void aboutToDisconnect(QAbstractSocket::SocketError, QString reason);
	void disconnected(QAbstractSocket::SocketError, QString reason);
	void connected();
	void pingRequested();
	void abortRequested();
protected slots:
	void message(Mumble::Protocol::TCPMessageType type, const QByteArray &);
	void serverConnectionConnected();
	void serverConnectionTimeoutOnConnect();
	void serverConnectionStateChanged(QAbstractSocket::SocketState);
	void serverConnectionClosed(QAbstractSocket::SocketError, const QString &);
	void setSslErrors(const QList< QSslError > &);
	void udpReady();
	void hostnameResolved();
private slots:
	void sendPingInternal();
	void abortConnection();
public slots:
	void sendPing();
};

using ServerHandlerPtr = std::shared_ptr< ServerHandler >;

#endif
