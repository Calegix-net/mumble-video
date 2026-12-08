// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

// End-to-end video call against a real server process.
//
// Everything else in the suite tests a layer in isolation. This starts the actual mumble-server binary,
// connects real TLS clients that speak the real protocol, and pushes video between them. It exists
// because the three worst bugs found in this area were all invisible to unit tests:
//
//   - the server could not generate its certificate at all, so no TLS connection could ever succeed;
//   - the UDP receive path still read at most 1024 bytes after the video MTU was raised to 1200, so
//     every fragment larger than the old limit was truncated and silently failed authentication;
//   - a subscription could be confirmed while no video actually flowed.
//
// None of those are visible without a server, a socket and two clients.

#include "Mumble.pb.h"
#include "MumbleProtocol.h"
#include "VideoFragmentation.h"
#include "VideoReceiver.h"
#include "VideoTransport.h"
#include "crypto/CryptStateOCB2.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QObject>
#include <QProcess>
#include <QScopeGuard>
#include <QStringList>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTextStream>
#include <QThread>
#include <QtNetwork/QSslSocket>
#include <QtNetwork/QUdpSocket>
#include <QtTest>

#include <algorithm>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

using namespace Mumble::Protocol;

namespace {

constexpr Version::full_t CLIENT_PROTOCOL = Version::fromComponents(1, 5, 0);

/// Set on the test server before it starts, so that a test can log in as SuperUser and change ACLs.
constexpr const char *SUPERUSER_PASSWORD = "video-call-test";

/// ChanACL::ShareVideo (ACL.h), as it goes on the wire in an ACL message.
constexpr std::uint32_t ACL_SHARE_VIDEO = 0x1000;

/// A minimal but genuine Mumble client: real TLS, real message framing, real crypto.
struct TestClient {
	QSslSocket tcp;
	QUdpSocket udp;
	CryptStateOCB2 audio;
	VideoCryptState video;
	unsigned int session = 0;
	QByteArray rx;
	quint16 port = 0;

	/// What this client says it is. The defaults are a client of this fork; advertiseVideo = false and
	/// framed = false stand in for a stock Mumble client.
	Version::full_t version = CLIENT_PROTOCOL;
	std::string release     = "TestVideoCall";
	bool advertiseVideo     = true;
	/// Whether this client's UDP carries a channel byte, which it must exactly when the server treats it
	/// as speaking video.
	bool framed = true;

	void sendTcp(const google::protobuf::Message &message, TCPMessageType type) {
		std::string body;
		message.SerializeToString(&body);

		QByteArray packet;
		packet.resize(static_cast< int >(6 + body.size()));

		auto *raw                               = reinterpret_cast< unsigned char * >(packet.data());
		*reinterpret_cast< quint16 * >(raw)     = qToBigEndian(static_cast< quint16 >(type));
		*reinterpret_cast< quint32 * >(raw + 2) = qToBigEndian(static_cast< quint32 >(body.size()));
		memcpy(raw + 6, body.data(), body.size());

		tcp.write(packet);
		tcp.flush();
	}

	/// Reads until a message of the wanted type arrives, handling the ones that set up crypto on the way.
	/// pollMilliseconds is how long each read waits for data; 0 makes a short call return at once. The types of
	/// the messages read past on the way go into @p passed, if given.
	bool waitFor(TCPMessageType want, QByteArray &out, int milliseconds = 5000, int pollMilliseconds = 200,
				 std::vector< TCPMessageType > *passed = nullptr) {
		QElapsedTimer timer;
		timer.start();

		for (;;) {
			// What has arrived already is read before waiting for more. Waiting first cost a whole poll for every
			// message of a burst that was in long before, so a test reading one saw a tenth of it a second.
			if (tcp.bytesAvailable() > 0) {
				rx.append(tcp.readAll());
			}

			while (rx.size() >= 6) {
				const auto *raw    = reinterpret_cast< const unsigned char * >(rx.constData());
				const quint16 type = qFromBigEndian< quint16 >(raw);
				const quint32 len  = qFromBigEndian< quint32 >(raw + 2);

				if (static_cast< quint32 >(rx.size()) < 6 + len) {
					break;
				}

				const QByteArray body = rx.mid(6, static_cast< qsizetype >(len));
				rx.remove(0, static_cast< qsizetype >(6 + len));

				if (type == static_cast< quint16 >(TCPMessageType::CryptSetup)) {
					MumbleProto::CryptSetup setup;
					setup.ParseFromArray(body.constData(), static_cast< int >(body.size()));
					audio.setKey(setup.key(), setup.client_nonce(), setup.server_nonce());
					// Video needs no key exchange of its own; both ends derive from the session key.
					video.deriveFromSessionKey(setup.key(), false);
				}

				if (type == static_cast< quint16 >(TCPMessageType::ServerSync)) {
					MumbleProto::ServerSync sync;
					sync.ParseFromArray(body.constData(), static_cast< int >(body.size()));
					session = sync.session();
				}

				if (type == static_cast< quint16 >(want)) {
					out = body;

					return true;
				}

				if (passed) {
					passed->push_back(static_cast< TCPMessageType >(type));
				}
			}

			if (timer.elapsed() >= milliseconds) {
				return false;
			}

			if (tcp.waitForReadyRead(pollMilliseconds)) {
				rx.append(tcp.readAll());
			}
		}
	}

	bool connectAndAuthenticate(const char *username, quint16 serverPort, const char *password = nullptr) {
		port = serverPort;

		tcp.setPeerVerifyMode(QSslSocket::VerifyNone);
		tcp.connectToHostEncrypted(QStringLiteral("127.0.0.1"), serverPort);

		if (!tcp.waitForEncrypted(10000)) {
			return false;
		}

		if (!udp.bind(QHostAddress::LocalHost, 0)) {
			return false;
		}

		MumbleProto::Version versionMessage;
		versionMessage.set_version_v2(version);
		versionMessage.set_release(release);
		versionMessage.set_os("linux");
		versionMessage.set_os_version("1");
		sendTcp(versionMessage, TCPMessageType::Version);

		MumbleProto::Authenticate authenticate;
		authenticate.set_username(username);
		if (password) {
			authenticate.set_password(password);
		}
		authenticate.set_opus(true);
		if (advertiseVideo) {
			authenticate.add_features(MumbleProto::FEATURE_VIDEO);
		}
		sendTcp(authenticate, TCPMessageType::Authenticate);

		QByteArray body;

		return waitFor(TCPMessageType::ServerSync, body);
	}

	/// Creates a permanent channel under Root, which takes a user allowed to, and returns its ID: 0 if it was
	/// not created.
	unsigned int createChannel(const std::string &name) {
		MumbleProto::ChannelState create;
		create.set_parent(0);
		create.set_name(name);
		sendTcp(create, TCPMessageType::ChannelState);

		QByteArray body;
		while (waitFor(TCPMessageType::ChannelState, body, 5000)) {
			MumbleProto::ChannelState state;
			if (state.ParseFromArray(body.constData(), static_cast< int >(body.size())) && state.name() == name
				&& state.has_channel_id()) {
				return state.channel_id();
			}
		}

		return 0;
	}

	/// Creates a channel as createChannel() does, denies everyone @p permissions in it (ChanACL bits, as on the
	/// wire) and waits until the server has made the change. Returns the channel's ID, or 0 if a step failed.
	unsigned int createChannelDenying(const std::string &name, std::uint32_t permissions) {
		const unsigned int channelID = createChannel(name);

		if (channelID == 0) {
			return 0;
		}

		MumbleProto::ACL acl;
		acl.set_channel_id(channelID);
		acl.set_inherit_acls(true);
		MumbleProto::ACL_ChanACL *deny = acl.add_acls();
		deny->set_apply_here(true);
		deny->set_apply_subs(true);
		deny->set_inherited(false);
		deny->set_group("all");
		deny->set_deny(permissions);
		sendTcp(acl, TCPMessageType::ACL);

		// The server takes one connection's messages in order, so the answer to this means the change is made.
		MumbleProto::ACL query;
		query.set_channel_id(channelID);
		query.set_query(true);
		sendTcp(query, TCPMessageType::ACL);

		QByteArray body;

		return waitFor(TCPMessageType::ACL, body) ? channelID : 0;
	}

	/// Moves this client into a channel, and waits until the server says it has.
	bool moveTo(unsigned int channelID) {
		MumbleProto::UserState move;
		move.set_session(session);
		move.set_channel_id(channelID);
		sendTcp(move, TCPMessageType::UserState);

		QByteArray body;
		while (waitFor(TCPMessageType::UserState, body, 5000)) {
			MumbleProto::UserState state;
			if (state.ParseFromArray(body.constData(), static_cast< int >(body.size())) && state.session() == session
				&& state.has_channel_id() && state.channel_id() == channelID) {
				return true;
			}
		}

		return false;
	}

	/// Applies to @p live, the streams of @p sender this client was last told are running, every announcement
	/// and end of one that arrives within @p milliseconds.
	std::set< unsigned int > liveStreamsOf(unsigned int sender, std::set< unsigned int > live, int milliseconds) {
		QElapsedTimer timer;
		timer.start();

		QByteArray body;
		while (timer.elapsed() < milliseconds
			   && waitFor(TCPMessageType::VideoState, body, milliseconds - static_cast< int >(timer.elapsed()), 100)) {
			MumbleProto::VideoState state;
			if (!state.ParseFromArray(body.constData(), static_cast< int >(body.size())) || state.session() != sender) {
				continue;
			}

			if (state.active()) {
				live.insert(state.stream_id());
			} else {
				live.erase(state.stream_id());
			}
		}

		return live;
	}

	/// Sends a retransmission request on the video channel, as a viewer does.
	bool sendNack(const MumbleUDP::VideoNack &nack) {
		const std::vector< byte > packet = encodeVideoNackPacket(nack);
		std::vector< byte > datagram;

		if (packet.empty() || !video.encrypt(packet, datagram)) {
			return false;
		}

		udp.writeDatagram(reinterpret_cast< const char * >(datagram.data()), static_cast< qint64 >(datagram.size()),
						  QHostAddress::LocalHost, port);

		return true;
	}

	/// Collects video datagrams for a while, returning the retransmission requests among them.
	std::vector< MumbleUDP::VideoNack > drainNacks(int milliseconds) {
		std::vector< MumbleUDP::VideoNack > nacks;

		QElapsedTimer timer;
		timer.start();

		while (timer.elapsed() < milliseconds) {
			if (!udp.waitForReadyRead(150)) {
				continue;
			}

			while (udp.hasPendingDatagrams()) {
				std::vector< byte > buffer(MAX_MEDIA_DATAGRAM_SIZE);

				const qint64 read =
					udp.readDatagram(reinterpret_cast< char * >(buffer.data()), static_cast< qint64 >(buffer.size()));

				if (read <= 0) {
					continue;
				}

				buffer.resize(static_cast< std::size_t >(read));

				std::vector< byte > plaintext;
				if (buffer[0] != MEDIA_CHANNEL_VIDEO || video.decrypt(buffer, plaintext) != VideoCryptState::Result::Ok
					|| plaintext.empty() || plaintext[0] != static_cast< byte >(UDPMessageType::VideoNack)) {
					continue;
				}

				MumbleUDP::VideoNack nack;
				if (nack.ParseFromArray(plaintext.data() + 1, static_cast< int >(plaintext.size() - 1))) {
					nacks.push_back(nack);
				}
			}
		}

		return nacks;
	}

	/// The server binds a UDP peer to a user only once it has decrypted something from them, so a client
	/// that has never spoken on the audio channel cannot receive video either.
	void establishUdpPath() {
		UDPPingEncoder< Role::Client > encoder(CLIENT_PROTOCOL);

		PingData ping;
		ping.timestamp = 1;

		sendOnAudioChannel(encoder.encodePingPacket(ping));
	}

	/// Encrypts one plaintext with the audio crypt state and sends it, framed or not as this client is.
	void sendOnAudioChannel(std::span< const byte > plaintext) {
		const std::size_t channelBytes = framed ? 1 : 0;

		std::vector< byte > datagram(plaintext.size() + 4 + channelBytes);
		if (framed) {
			datagram[0] = MEDIA_CHANNEL_AUDIO;
		}
		audio.encrypt(plaintext.data(), datagram.data() + channelBytes, static_cast< unsigned int >(plaintext.size()));

		udp.writeDatagram(reinterpret_cast< const char * >(datagram.data()), static_cast< qint64 >(datagram.size()),
						  QHostAddress::LocalHost, port);
	}

	/// Sends one Opus voice packet to the server over UDP. Its content is never decoded on the way.
	void sendVoice(std::uint64_t frameNumber) {
		static const std::vector< byte > opus(40, 0x42);

		UDPAudioEncoder< Role::Client > encoder(CLIENT_PROTOCOL);

		AudioData voice;
		voice.payload     = { opus.data(), opus.size() };
		voice.frameNumber = frameNumber;
		voice.usedCodec   = AudioCodec::Opus;

		sendOnAudioChannel(encoder.encodeAudioPacket(voice));
	}

	/// Sends one plaintext through the TCP voice tunnel, the way a client without a UDP path talks.
	void sendOverTunnel(std::span< const byte > plaintext) {
		QByteArray packet;
		packet.resize(static_cast< int >(6 + plaintext.size()));

		auto *raw                               = reinterpret_cast< unsigned char * >(packet.data());
		*reinterpret_cast< quint16 * >(raw)     = qToBigEndian(static_cast< quint16 >(TCPMessageType::UDPTunnel));
		*reinterpret_cast< quint32 * >(raw + 2) = qToBigEndian(static_cast< quint32 >(plaintext.size()));
		memcpy(raw + 6, plaintext.data(), plaintext.size());

		tcp.write(packet);
		tcp.flush();
	}

	/// Collects UDP for a while, returning how many voice packets from @p senderSession decrypted and
	/// decoded under this client's own framing.
	int drainVoice(std::uint32_t senderSession, int milliseconds) {
		UDPDecoder< Role::Client > decoder(CLIENT_PROTOCOL);

		QElapsedTimer timer;
		timer.start();

		int received = 0;

		while (timer.elapsed() < milliseconds) {
			if (!udp.waitForReadyRead(150)) {
				continue;
			}

			while (udp.hasPendingDatagrams()) {
				std::vector< byte > buffer(MAX_MEDIA_DATAGRAM_SIZE);

				const qint64 read =
					udp.readDatagram(reinterpret_cast< char * >(buffer.data()), static_cast< qint64 >(buffer.size()));

				const std::size_t channelBytes = framed ? 1 : 0;

				if (read < static_cast< qint64 >(4 + channelBytes)) {
					continue;
				}

				if (framed && buffer[0] != MEDIA_CHANNEL_AUDIO) {
					continue;
				}

				const auto ciphertextSize =
					static_cast< unsigned int >(static_cast< std::size_t >(read) - channelBytes);

				std::vector< byte > plaintext(ciphertextSize);

				if (!audio.decrypt(buffer.data() + channelBytes, plaintext.data(), ciphertextSize)) {
					continue;
				}

				if (decoder.decode(std::span< const byte >(plaintext.data(), ciphertextSize - 4))
					&& decoder.getMessageType() == UDPMessageType::Audio
					&& decoder.getAudioData().senderSession == senderSession) {
					received++;
				}
			}
		}

		return received;
	}

	/// Collects video datagrams for a while, returning how many decrypted successfully.
	int drainVideo(VideoReassembler &reassembler, std::uint32_t senderSession, VideoUnit &unit, bool &complete,
				   int milliseconds) {
		QElapsedTimer timer;
		timer.start();

		int received = 0;

		while (timer.elapsed() < milliseconds) {
			if (!udp.waitForReadyRead(150)) {
				continue;
			}

			while (udp.hasPendingDatagrams()) {
				std::vector< byte > buffer(MAX_MEDIA_DATAGRAM_SIZE);

				const qint64 read =
					udp.readDatagram(reinterpret_cast< char * >(buffer.data()), static_cast< qint64 >(buffer.size()));

				if (read <= 0) {
					continue;
				}

				buffer.resize(static_cast< std::size_t >(read));

				if (buffer[0] != MEDIA_CHANNEL_VIDEO) {
					continue;
				}

				received++;

				std::vector< byte > plaintext;

				if (video.decrypt(buffer, plaintext) != VideoCryptState::Result::Ok) {
					continue;
				}

				if (reassembler.processPacket(plaintext, senderSession, static_cast< std::uint64_t >(timer.elapsed()),
											  unit)
					== VideoReassemblyResult::Complete) {
					complete = true;
				}
			}
		}

		return received;
	}
};

/// The plaintext of one voice packet carrying @p opusBytes of Opus data, built field by field rather than with
/// UDPAudioEncoder so that it can be bigger than anything a real client sends.
std::vector< byte > handmadeVoice(std::size_t opusBytes, bool toServerLoopback) {
	MumbleUDP::Audio audio;

	if (toServerLoopback) {
		audio.set_target(ReservedTargetIDs::SERVER_LOOPBACK);
	}

	audio.set_frame_number(1);
	audio.set_opus_data(std::string(opusBytes, 'A'));

	std::string body;
	audio.SerializeToString(&body);

	std::vector< byte > plaintext(1, static_cast< byte >(UDPMessageType::Audio));
	plaintext.insert(plaintext.end(), body.begin(), body.end());

	return plaintext;
}

} // namespace

class TestVideoCall : public QObject {
	Q_OBJECT

private slots:
	void initTestCase();
	void cleanupTestCase();

	void aVideoCallWorksEndToEnd();
	void anUnsubscribedClientReceivesNothing();
	void aClientJoiningLaterLearnsOfExistingStreams();
	void aKeyframeRequestReachesTheSenderOnceASecond();
	void eachOfASendersStreamsGetsItsOwnKeyframe();
	void anUnsubscribeNeverAsksForAKeyframe();
	void aDeniedSubscriptionGetsAnExplicitReply();
	void recoveryRequestsDoNotKeepASilentStreamAlive();
	void aRapidlyToggledShareStillReachesViewers();
	void aStockClientKeepsItsVoiceOnUdp();
	void aStockClientIsNeverToldAboutVideo();
	void aReleaseFromBeforeTheAdvertisementStillSpeaksVideo();
	void theServerAdvertisesVideoAndItsLimits();
	void theVideoLimitsAreEnforced();
	void anOversizedVoicePacketCarriesNobodyElsesVoice();
	void aVoicePacketTooBigToRelayCarriesNobodyElsesVoice();
	void aSharerWhoDisconnectsMidStreamIsForgotten();
	void aRetransmissionRequestNamesEachFragmentOnce();
	void aResentFragmentReachesOnlyTheViewerWhoAsked();
	void aSharerWhoMayNoLongerShareIsForgotten();
	void aSharerCannotStartStreamsWithoutLimit();
	void videoDenialsAreLoggedSparingly();
	void anUnsubscribeSaysNothingAboutAStream();
	void aViewerGetsFreshKeysBeforeItsVideoSequenceRunsOut();

private:
	QTemporaryDir m_dir;
	QProcess m_server;
	quint16 m_port = 0;

	/// Starts a server in @p name, a directory of its own under m_dir (m_dir itself if empty), configured as
	/// every test's server is and then by @p extraIni, and waits until it accepts connections.
	bool startServer(QProcess &process, quint16 &port, const QString &name, const QString &extraIni);
	static void stopServer(QProcess &process);
	/// How many lines of the main server's log contain all of @p needles; -1 if it cannot be read.
	int serverLogLines(const QStringList &needles) const;
};

void TestVideoCall::aDeniedSubscriptionGetsAnExplicitReply() {
	TestClient alice;
	QVERIFY(alice.connectAndAuthenticate("alice-denied", m_port));
	MumbleProto::VideoSubscribe request;
	request.set_session(alice.session);
	request.set_stream_id(123);
	request.set_subscribe(true);
	request.set_request_keyframe(true);
	alice.sendTcp(request, TCPMessageType::VideoSubscribe);
	QByteArray body;
	QVERIFY2(alice.waitFor(TCPMessageType::VideoSubscribe, body), "subscription denial left the viewer waiting");
	MumbleProto::VideoSubscribe reply;
	QVERIFY(reply.ParseFromArray(body.constData(), static_cast< int >(body.size())));
	QCOMPARE(reply.session(), alice.session);
	QCOMPARE(reply.stream_id(), 123u);
	QVERIFY(!reply.subscribe());
	QVERIFY(!reply.request_keyframe());
}

bool TestVideoCall::startServer(QProcess &process, quint16 &port, const QString &name, const QString &extraIni) {
	// A port the kernel just told us was free, so parallel test runs do not collide.
	{
		QTcpServer probe;

		if (!probe.listen(QHostAddress::LocalHost, 0)) {
			return false;
		}

		port = probe.serverPort();
	}

	const QString dir = name.isEmpty() ? m_dir.path() : m_dir.filePath(name);

	if (!QDir().mkpath(dir)) {
		return false;
	}

	const QString ini = QDir(dir).filePath(QStringLiteral("mumble-server.ini"));

	QFile file(ini);

	if (!file.open(QIODevice::WriteOnly | QIODevice::Text)) {
		return false;
	}

	QTextStream out(&file);
	out << "database=" << QDir(dir).filePath(QStringLiteral("server.sqlite")) << "\n";
	out << "host=127.0.0.1\n";
	out << "port=" << port << "\n";
	out << "users=10\n";
	out << "timeout=120\n";
	// Every test connects from loopback; this is intentional churn, not a password attack.
	out << "autobanAttempts=0\n";
	// Video limits low enough to be hit by a test, and different from the defaults so the advertisement
	// is seen to come from the configuration.
	out << "videobandwidth=5000000\n";
	out << "videostreamsperchannel=2\n";
	// Nothing here should reach the network or a real registry.
	out << "registername=\n";
	out << "registerurl=\n";
	out << extraIni;
	file.close();

	// The default server and its SuperUser account come into being here, with a password a test can log in with.
	// In the foreground, as the server itself below: on its own the program detaches, so this returned before
	// the password was set, and terminate() in cleanupTestCase() reached a parent long gone, leaving the real
	// server running after every run.
	if (QProcess::execute(QStringLiteral(MUMBLE_SERVER_BINARY),
						  { QStringLiteral("--foreground"), QStringLiteral("-i"), ini, QStringLiteral("--set-su-pw"),
							QString::fromLatin1(SUPERUSER_PASSWORD) })
		!= 0) {
		return false;
	}

	// In the foreground the server writes its log to standard error and ignores a logfile setting, so its log is
	// what it prints. That goes to server.log in its directory, where a test can read it, rather than into a
	// pipe nobody reads.
	process.setProgram(QStringLiteral(MUMBLE_SERVER_BINARY));
	process.setArguments({ QStringLiteral("--foreground"), QStringLiteral("-i"), ini });
	process.setWorkingDirectory(dir);
	process.setProcessChannelMode(QProcess::MergedChannels);
	process.setStandardOutputFile(QDir(dir).filePath(QStringLiteral("server.log")), QIODevice::Append);
	process.start();

	if (!process.waitForStarted(10000)) {
		return false;
	}

	// Wait for it to actually accept connections rather than sleeping a guessed interval.
	QElapsedTimer timer;
	timer.start();

	while (timer.elapsed() < 30000) {
		if (process.state() != QProcess::Running) {
			return false;
		}

		QSslSocket probe;
		probe.setPeerVerifyMode(QSslSocket::VerifyNone);
		probe.connectToHostEncrypted(QStringLiteral("127.0.0.1"), port);

		if (probe.waitForEncrypted(1000)) {
			probe.abort();

			return true;
		}

		QThread::msleep(250);
	}

	return false;
}

void TestVideoCall::stopServer(QProcess &process) {
	if (process.state() != QProcess::NotRunning) {
		process.terminate();

		if (!process.waitForFinished(5000)) {
			process.kill();
			process.waitForFinished(5000);
		}
	}
}

int TestVideoCall::serverLogLines(const QStringList &needles) const {
	QFile file(m_dir.filePath(QStringLiteral("server.log")));

	if (!file.open(QIODevice::ReadOnly | QIODevice::Text)) {
		return -1;
	}

	int count = 0;

	while (!file.atEnd()) {
		const QString line = QString::fromUtf8(file.readLine());

		if (std::all_of(needles.begin(), needles.end(),
						[&line](const QString &needle) { return line.contains(needle); })) {
			count++;
		}
	}

	return count;
}

void TestVideoCall::recoveryRequestsDoNotKeepASilentStreamAlive() {
	TestClient alice;
	TestClient bob;
	QVERIFY(alice.connectAndAuthenticate("alice-silent", m_port));
	QVERIFY(bob.connectAndAuthenticate("bob-recovery", m_port));
	MumbleProto::VideoState announcement;
	announcement.set_stream_id(42);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	alice.sendTcp(announcement, TCPMessageType::VideoState);
	QByteArray body;
	QVERIFY(bob.waitFor(TCPMessageType::VideoState, body));
	MumbleProto::VideoSubscribe request;
	request.set_session(alice.session);
	request.set_stream_id(42);
	request.set_subscribe(true);
	request.set_request_keyframe(true);
	QElapsedTimer elapsed;
	elapsed.start();
	bool ended = false;
	// checkTimeout polls every 15.5 seconds, so a 30-second deadline may be observed at 46.5 seconds.
	while (elapsed.elapsed() < 50000 && !ended) {
		bob.sendTcp(request, TCPMessageType::VideoSubscribe);
		if (bob.waitFor(TCPMessageType::VideoState, body, 1000)) {
			MumbleProto::VideoState state;
			QVERIFY(state.ParseFromArray(body.constData(), static_cast< int >(body.size())));
			ended = state.session() == alice.session && state.stream_id() == 42 && !state.active();
		}
	}
	QVERIFY2(ended, "repeated recovery requests postponed the silent-stream timeout");
}

void TestVideoCall::initTestCase() {
	QVERIFY(m_dir.isValid());

	if (!QFile::exists(QStringLiteral(MUMBLE_SERVER_BINARY))) {
		QSKIP("mumble-server was not built");
	}

	QVERIFY2(startServer(m_server, m_port, QString(), QString()), "the server did not come up");
}

void TestVideoCall::cleanupTestCase() {
	stopServer(m_server);
}

void TestVideoCall::aVideoCallWorksEndToEnd() {
	TestClient alice;
	TestClient bob;

	QVERIFY2(alice.connectAndAuthenticate("alice", m_port), "alice could not authenticate");
	QVERIFY2(bob.connectAndAuthenticate("bob", m_port), "bob could not authenticate");
	QVERIFY(alice.session != bob.session);

	alice.establishUdpPath();
	bob.establishUdpPath();
	QThread::msleep(500);

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(0);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_TiledImage);
	announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
	alice.sendTcp(announcement, TCPMessageType::VideoState);

	QByteArray body;
	QVERIFY2(bob.waitFor(TCPMessageType::VideoState, body), "the announcement was not relayed to bob");

	MumbleProto::VideoState relayed;
	QVERIFY(relayed.ParseFromArray(body.constData(), static_cast< int >(body.size())));

	// The server owns this field. If a client could set it, anyone could announce a stream in someone
	// else's name.
	QCOMPARE(relayed.session(), alice.session);

	MumbleProto::VideoSubscribe subscribe;
	subscribe.set_session(alice.session);
	subscribe.set_stream_id(0);
	subscribe.set_subscribe(true);
	bob.sendTcp(subscribe, TCPMessageType::VideoSubscribe);

	QByteArray confirmation;
	QVERIFY2(bob.waitFor(TCPMessageType::VideoSubscribe, confirmation), "the subscription was not confirmed");

	// Deliberately larger than one datagram, so this exercises fragmentation, the per-recipient
	// re-encryption and reassembly rather than a single lucky packet.
	std::vector< byte > payload(4000);

	for (std::size_t i = 0; i < payload.size(); ++i) {
		payload[i] = static_cast< byte >((i * 7) & 0xFF);
	}

	VideoUnitHeader header;
	header.streamID    = 0;
	header.frameNumber = 1;
	header.unitID      = 0;
	header.isKeyframe  = true;
	header.isFrameEnd  = true;
	header.width       = 640;
	header.height      = 480;

	VideoFragmenter fragmenter;
	QVERIFY(fragmenter.fragment(header, payload));
	QVERIFY(fragmenter.packets().size() > 1);

	for (const std::vector< byte > &packet : fragmenter.packets()) {
		std::vector< byte > datagram;
		QVERIFY(alice.video.encrypt(packet, datagram));

		// Every fragment but the last is full sized. These are the ones that were being truncated when
		// the receive path still read at most MAX_UDP_PACKET_SIZE.
		QVERIFY(datagram.size() <= MAX_VIDEO_DATAGRAM_SIZE);

		alice.udp.writeDatagram(reinterpret_cast< const char * >(datagram.data()),
								static_cast< qint64 >(datagram.size()), QHostAddress::LocalHost, m_port);
	}

	VideoReassembler reassembler;
	VideoUnit unit;
	bool complete = false;

	const int received = bob.drainVideo(reassembler, alice.session, unit, complete, 5000);

	QVERIFY2(received > 0, "bob received no video datagrams at all");
	QCOMPARE(static_cast< std::size_t >(received), fragmenter.packets().size());
	QVERIFY2(complete, "the unit never reassembled");

	QCOMPARE(unit.payload, payload);
	QCOMPARE(unit.header.senderSession, alice.session);
	QCOMPARE(unit.header.width, 640u);
	QCOMPARE(unit.header.height, 480u);
}

// A stream announces itself once, when it starts. Anyone who connects after that moment has to be told
// separately, or they subscribe to nothing and sit showing an empty grid while the sender is plainly
// sharing - which is exactly how this shipped: whoever joined second saw nothing until the sender
// toggled sharing off and on again.
void TestVideoCall::aClientJoiningLaterLearnsOfExistingStreams() {
	TestClient alice;
	QVERIFY2(alice.connectAndAuthenticate("alice-early", m_port), "alice could not authenticate");

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(7);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
	announcement.set_width(640);
	announcement.set_height(480);
	alice.sendTcp(announcement, TCPMessageType::VideoState);

	QThread::msleep(300);

	// Only now does the second client appear, with the announcement already long past.
	TestClient bob;
	QVERIFY2(bob.connectAndAuthenticate("bob-late", m_port), "bob could not authenticate");

	QByteArray body;
	QVERIFY2(bob.waitFor(TCPMessageType::VideoState, body),
			 "the existing stream was never announced to the late joiner");

	MumbleProto::VideoState replayed;
	QVERIFY(replayed.ParseFromArray(body.constData(), static_cast< int >(body.size())));

	QCOMPARE(replayed.session(), alice.session);
	QCOMPARE(replayed.stream_id(), 7u);
	QVERIFY(replayed.active());

	// The codec has to survive the replay too. Without it the receiver has no decoder to pick and drops
	// every unit it is about to be sent.
	QCOMPARE(replayed.codec(), MumbleProto::VideoState_Codec_VP8);
	QCOMPARE(replayed.width(), 640u);
}

// The only loss-recovery mechanism in the protocol. A new subscriber can decode nothing until a
// keyframe arrives, so its request has to reach the sender - but at most once per second per sender,
// because a keyframe costs several normal frames and a burst of subscribers would otherwise multiply
// into the sender's uplink.
void TestVideoCall::aKeyframeRequestReachesTheSenderOnceASecond() {
	TestClient alice;
	TestClient bob;

	QVERIFY(alice.connectAndAuthenticate("alice-kf", m_port));
	QVERIFY(bob.connectAndAuthenticate("bob-kf", m_port));

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(3);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	alice.sendTcp(announcement, TCPMessageType::VideoState);

	QByteArray ignored;
	QVERIFY(bob.waitFor(TCPMessageType::VideoState, ignored));

	MumbleProto::VideoSubscribe subscribe;
	subscribe.set_session(alice.session);
	subscribe.set_stream_id(3);
	subscribe.set_subscribe(true);
	subscribe.set_request_keyframe(true);
	bob.sendTcp(subscribe, TCPMessageType::VideoSubscribe);

	QByteArray body;
	QVERIFY2(alice.waitFor(TCPMessageType::VideoSubscribe, body), "the keyframe request never reached the sender");

	MumbleProto::VideoSubscribe relayed;
	QVERIFY(relayed.ParseFromArray(body.constData(), static_cast< int >(body.size())));

	QVERIFY(relayed.request_keyframe());
	// Addressed by the sender's own session, which is how the sending client knows the message concerns
	// its stream rather than somebody else's refusal.
	QCOMPARE(relayed.session(), alice.session);
	QCOMPARE(relayed.stream_id(), 3u);

	// The subscriber's own confirmation must not reflect the request back at it, where it would read as
	// a request for the subscriber's stream.
	QByteArray echoBody;
	QVERIFY(bob.waitFor(TCPMessageType::VideoSubscribe, echoBody));

	MumbleProto::VideoSubscribe echo;
	QVERIFY(echo.ParseFromArray(echoBody.constData(), static_cast< int >(echoBody.size())));
	QVERIFY(!echo.request_keyframe());

	// A second request inside the window is absorbed by the server.
	bob.sendTcp(subscribe, TCPMessageType::VideoSubscribe);

	QByteArray second;
	QVERIFY2(!alice.waitFor(TCPMessageType::VideoSubscribe, second, 700),
			 "a second request inside the rate-limit window was relayed");

	// And after the window has passed, requests work again - the limit is a throttle, not a fuse.
	QThread::msleep(1200);
	bob.sendTcp(subscribe, TCPMessageType::VideoSubscribe);
	QVERIFY2(alice.waitFor(TCPMessageType::VideoSubscribe, second), "the rate limit never re-opened");
}

// The limit is per stream. A screen and its audio are two streams of one sender, and asking for one must
// not use up the other's request - as it did when the server kept one slot per sender.
void TestVideoCall::eachOfASendersStreamsGetsItsOwnKeyframe() {
	TestClient alice;
	TestClient bob;

	QVERIFY(alice.connectAndAuthenticate("alice-kf2", m_port));
	QVERIFY(bob.connectAndAuthenticate("bob-kf2", m_port));

	for (const std::uint32_t streamID : { 30u, 31u }) {
		MumbleProto::VideoState announcement;
		announcement.set_stream_id(streamID);
		announcement.set_active(true);
		announcement.set_codec(streamID == 30u ? MumbleProto::VideoState_Codec_VP9
											   : MumbleProto::VideoState_Codec_OpusAudio);
		announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Display);
		alice.sendTcp(announcement, TCPMessageType::VideoState);

		QByteArray ignored;
		QVERIFY(bob.waitFor(TCPMessageType::VideoState, ignored));
	}

	for (const std::uint32_t streamID : { 30u, 31u }) {
		MumbleProto::VideoSubscribe subscribe;
		subscribe.set_session(alice.session);
		subscribe.set_stream_id(streamID);
		subscribe.set_subscribe(true);
		subscribe.set_request_keyframe(true);
		bob.sendTcp(subscribe, TCPMessageType::VideoSubscribe);
	}

	std::set< std::uint32_t > asked;
	QByteArray body;
	while (asked.size() < 2 && alice.waitFor(TCPMessageType::VideoSubscribe, body, 2000)) {
		MumbleProto::VideoSubscribe relayed;
		QVERIFY(relayed.ParseFromArray(body.constData(), static_cast< int >(body.size())));
		QVERIFY(relayed.request_keyframe());
		asked.insert(relayed.stream_id());
	}

	QVERIFY2(asked.count(30u) == 1, "the picture's keyframe request did not reach the sender");
	QVERIFY2(asked.count(31u) == 1, "the audio's keyframe request was swallowed by the picture's");
}

// Someone who has just stopped watching has no use for a keyframe, and asking costs the sender's uplink.
void TestVideoCall::anUnsubscribeNeverAsksForAKeyframe() {
	TestClient alice;
	TestClient bob;

	QVERIFY(alice.connectAndAuthenticate("alice-kf3", m_port));
	QVERIFY(bob.connectAndAuthenticate("bob-kf3", m_port));

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(32);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	alice.sendTcp(announcement, TCPMessageType::VideoState);

	QByteArray body;
	QVERIFY(bob.waitFor(TCPMessageType::VideoState, body));

	MumbleProto::VideoSubscribe subscribe;
	subscribe.set_session(alice.session);
	subscribe.set_stream_id(32);
	subscribe.set_subscribe(true);
	bob.sendTcp(subscribe, TCPMessageType::VideoSubscribe);
	QVERIFY(bob.waitFor(TCPMessageType::VideoSubscribe, body));

	MumbleProto::VideoSubscribe unsubscribe;
	unsubscribe.set_session(alice.session);
	unsubscribe.set_stream_id(32);
	unsubscribe.set_subscribe(false);
	unsubscribe.set_request_keyframe(true);
	bob.sendTcp(unsubscribe, TCPMessageType::VideoSubscribe);

	QVERIFY2(!alice.waitFor(TCPMessageType::VideoSubscribe, body, 1500),
			 "a keyframe request riding on an unsubscribe reached the sender");
}

void TestVideoCall::anUnsubscribedClientReceivesNothing() {
	// Routing is subscription-based, and this is the property that makes that a security boundary rather
	// than a bandwidth optimisation: being present on the server, and knowing the sender's session id
	// from the user list, must not be enough to receive someone's camera.
	TestClient alice;
	TestClient carol;

	QVERIFY(alice.connectAndAuthenticate("alice2", m_port));
	QVERIFY(carol.connectAndAuthenticate("carol", m_port));

	alice.establishUdpPath();
	carol.establishUdpPath();
	QThread::msleep(500);

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(0);
	announcement.set_active(true);
	alice.sendTcp(announcement, TCPMessageType::VideoState);

	QByteArray body;
	QVERIFY(carol.waitFor(TCPMessageType::VideoState, body));

	// Carol deliberately does not subscribe.

	std::vector< byte > payload(2000, 0x5A);

	VideoUnitHeader header;
	header.streamID    = 0;
	header.frameNumber = 1;
	header.isKeyframe  = true;

	VideoFragmenter fragmenter;
	QVERIFY(fragmenter.fragment(header, payload));

	for (const std::vector< byte > &packet : fragmenter.packets()) {
		std::vector< byte > datagram;
		QVERIFY(alice.video.encrypt(packet, datagram));
		alice.udp.writeDatagram(reinterpret_cast< const char * >(datagram.data()),
								static_cast< qint64 >(datagram.size()), QHostAddress::LocalHost, m_port);
	}

	VideoReassembler reassembler;
	VideoUnit unit;
	bool complete = false;

	const int received = carol.drainVideo(reassembler, alice.session, unit, complete, 1500);

	QCOMPARE(received, 0);
	QVERIFY(!complete);
}


void TestVideoCall::aRapidlyToggledShareStillReachesViewers() {
	TestClient alice;
	QVERIFY2(alice.connectAndAuthenticate("alice-toggle", m_port), "alice could not authenticate");
	TestClient bob;
	QVERIFY2(bob.connectAndAuthenticate("bob-toggle", m_port), "bob could not authenticate");

	// Alice toggles a share on and off faster than the server's message bucket refills. Each "on" is a
	// fresh stream id - a genuine start - and the "off" frees it, so she never holds more than one live
	// stream and never approaches the per-sender cap. The final "on" must still reach Bob. Before the fix,
	// active=true was charged to the general message leaky-bucket (burst 5, 1/s); once it emptied, the
	// later starts were dropped silently, and the share that was actually live was invisible to every
	// viewer - exactly the "loses track of whose camera/screen is on" failure a fast toggle produced.
	const int cycles              = 8;
	std::uint32_t lastStreamId    = 0;
	for (int i = 0; i < cycles; ++i) {
		const std::uint32_t id = 1000 + static_cast< std::uint32_t >(i);
		lastStreamId           = id;

		MumbleProto::VideoState on;
		on.set_stream_id(id);
		on.set_active(true);
		on.set_codec(MumbleProto::VideoState_Codec_VP8);
		on.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
		on.set_width(640);
		on.set_height(480);
		alice.sendTcp(on, TCPMessageType::VideoState);

		MumbleProto::VideoState off;
		off.set_stream_id(id);
		off.set_active(false);
		alice.sendTcp(off, TCPMessageType::VideoState);
	}

	// Bob must have been told the final stream started - not merely one of the first few before the bucket
	// ran dry.
	bool sawFinalStart = false;
	QElapsedTimer timer;
	timer.start();
	while (timer.elapsed() < 4000) {
		QByteArray body;
		if (!bob.waitFor(TCPMessageType::VideoState, body, 500)) {
			continue;
		}

		MumbleProto::VideoState state;
		if (!state.ParseFromArray(body.constData(), static_cast< int >(body.size()))) {
			continue;
		}

		if (state.active() && state.stream_id() == lastStreamId) {
			sawFinalStart = true;
			break;
		}
	}

	QVERIFY2(sawFinalStart, "the final toggled-on share never reached the viewer - a genuine start was rate-limited away");
}

// A stock Mumble client puts no channel byte in front of its datagrams and expects none back. Before the
// server framed per client, it read the first byte of a stock client's ciphertext - a rolling IV byte - as
// the channel byte, so the client's UDP never verified and it fell back to tunnelling its voice over TCP.
void TestVideoCall::aStockClientKeepsItsVoiceOnUdp() {
	TestClient erin;
	TestClient dave;
	dave.advertiseVideo = false;
	dave.framed         = false;

	QVERIFY(erin.connectAndAuthenticate("erin-voice", m_port));
	QVERIFY(dave.connectAndAuthenticate("dave-voice", m_port));

	// The server sends voice over UDP only to someone it has had voice from over UDP.
	erin.sendVoice(1);
	dave.sendVoice(1);
	QThread::msleep(300);
	erin.drainVoice(dave.session, 200);
	dave.drainVoice(erin.session, 200);

	// More than one IV byte's worth, so a server still reading the first byte as a channel byte would
	// have to get lucky every time.
	for (std::uint64_t frame = 2; frame < 22; ++frame) {
		dave.sendVoice(frame);
	}
	QVERIFY2(erin.drainVoice(dave.session, 1500) >= 15, "a stock client's voice did not reach a video client over UDP");

	for (std::uint64_t frame = 2; frame < 22; ++frame) {
		erin.sendVoice(frame);
	}
	QVERIFY2(dave.drainVoice(erin.session, 1500) >= 15,
			 "a video client's voice did not reach a stock client as plain UDP");
}

void TestVideoCall::aStockClientIsNeverToldAboutVideo() {
	TestClient alice;
	TestClient george;
	TestClient frank;
	frank.advertiseVideo = false;
	frank.framed         = false;

	QVERIFY(alice.connectAndAuthenticate("alice-stock", m_port));
	QVERIFY(george.connectAndAuthenticate("george-stock", m_port));
	QVERIFY(frank.connectAndAuthenticate("frank-stock", m_port));

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(11);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
	alice.sendTcp(announcement, TCPMessageType::VideoState);

	QByteArray body;
	QVERIFY2(george.waitFor(TCPMessageType::VideoState, body), "a video client was not told about the stream");
	QVERIFY2(!frank.waitFor(TCPMessageType::VideoState, body, 1000), "a stock client was sent a VideoState");

	// Nor replayed to one that joins after the stream started.
	TestClient hank;
	hank.advertiseVideo = false;
	hank.framed         = false;
	QVERIFY(hank.connectAndAuthenticate("hank-stock", m_port));
	QVERIFY2(!hank.waitFor(TCPMessageType::VideoState, body, 1000), "a stock client was replayed a VideoState");

	// And a subscription from one is ignored rather than answered.
	MumbleProto::VideoSubscribe subscribe;
	subscribe.set_session(alice.session);
	subscribe.set_stream_id(11);
	subscribe.set_subscribe(true);
	subscribe.set_request_keyframe(true);
	frank.sendTcp(subscribe, TCPMessageType::VideoSubscribe);

	QVERIFY2(!frank.waitFor(TCPMessageType::VideoSubscribe, body, 700), "a stock client's subscription was answered");
	QVERIFY2(!alice.waitFor(TCPMessageType::VideoSubscribe, body, 300),
			 "a stock client's keyframe request reached the sender");
}

// v1.7.0 to v1.9.1 of this fork speak video but advertise nothing. They are recognised by reporting exactly
// version 1.7.0 and release "1.7.0", and must keep working against a newer server.
void TestVideoCall::aReleaseFromBeforeTheAdvertisementStillSpeaksVideo() {
	TestClient alice;
	TestClient legacy;
	legacy.version        = Version::fromComponents(1, 7, 0);
	legacy.release        = "1.7.0";
	legacy.advertiseVideo = false;
	legacy.framed         = true;

	QVERIFY(alice.connectAndAuthenticate("alice-legacy", m_port));
	QVERIFY(legacy.connectAndAuthenticate("legacy-1.9.1", m_port));

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(12);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
	alice.sendTcp(announcement, TCPMessageType::VideoState);

	QByteArray body;
	QVERIFY2(legacy.waitFor(TCPMessageType::VideoState, body), "a pre-advertisement release was not told about video");

	alice.sendVoice(1);
	legacy.sendVoice(1);
	QThread::msleep(300);
	alice.drainVoice(legacy.session, 200);

	for (std::uint64_t frame = 2; frame < 12; ++frame) {
		legacy.sendVoice(frame);
	}
	QVERIFY2(alice.drainVoice(legacy.session, 1500) >= 8, "a pre-advertisement release's framed voice was refused");
}

// Without this a client has to guess whether the server has video at all. Every client gets it; one that
// does not know the fields ignores them.
void TestVideoCall::theServerAdvertisesVideoAndItsLimits() {
	TestClient alice;
	alice.advertiseVideo = false;
	alice.framed         = false;
	QVERIFY(alice.connectAndAuthenticate("alice-config", m_port));

	QByteArray body;
	QVERIFY2(alice.waitFor(TCPMessageType::ServerConfig, body), "no ServerConfig arrived");

	MumbleProto::ServerConfig config;
	QVERIFY(config.ParseFromArray(body.constData(), static_cast< int >(body.size())));

	QVERIFY2(std::find(config.features().begin(), config.features().end(), MumbleProto::FEATURE_VIDEO)
				 != config.features().end(),
			 "FEATURE_VIDEO was not advertised");
	QCOMPARE(config.max_video_bandwidth(), 5000000u);
	QCOMPARE(config.max_video_streams_per_channel(), 2u);
}

void TestVideoCall::theVideoLimitsAreEnforced() {
	TestClient alice;
	TestClient bob;
	TestClient carol;
	TestClient viewer;

	QVERIFY(alice.connectAndAuthenticate("alice-limits", m_port));
	QVERIFY(bob.connectAndAuthenticate("bob-limits", m_port));
	QVERIFY(carol.connectAndAuthenticate("carol-limits", m_port));
	QVERIFY(viewer.connectAndAuthenticate("viewer-limits", m_port));

	const auto announce = [](TestClient &client, std::uint32_t streamID, std::uint32_t bandwidth) {
		MumbleProto::VideoState announcement;
		announcement.set_stream_id(streamID);
		announcement.set_active(true);
		announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
		announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
		announcement.set_target_bandwidth(bandwidth);
		client.sendTcp(announcement, TCPMessageType::VideoState);
	};

	const auto nextAnnouncement = [&viewer](MumbleProto::VideoState &state, int milliseconds) {
		QByteArray body;
		return viewer.waitFor(TCPMessageType::VideoState, body, milliseconds)
			   && state.ParseFromArray(body.constData(), static_cast< int >(body.size()));
	};

	MumbleProto::VideoState relayed;

	// Asking for more than max_video_bandwidth is relayed as max_video_bandwidth.
	announce(alice, 20, 50000000);
	QVERIFY2(nextAnnouncement(relayed, 5000), "the first share was not relayed");
	QCOMPARE(relayed.session(), alice.session);
	QCOMPARE(relayed.target_bandwidth(), 5000000u);

	announce(bob, 21, 1000000);
	QVERIFY2(nextAnnouncement(relayed, 5000), "the second share was not relayed");
	QCOMPARE(relayed.session(), bob.session);
	QCOMPARE(relayed.target_bandwidth(), 1000000u);

	// A third person sharing in the channel is one too many, and is told why.
	announce(carol, 22, 1000000);
	QByteArray denial;
	QVERIFY2(carol.waitFor(TCPMessageType::PermissionDenied, denial), "the third share was not refused");
	QVERIFY2(!nextAnnouncement(relayed, 700), "the refused share was relayed anyway");

	// Someone already sharing may add a stream: the limit counts people, not streams.
	announce(alice, 23, 1000000);
	QVERIFY2(nextAnnouncement(relayed, 5000), "a sharer's second stream was refused");
	QCOMPARE(relayed.session(), alice.session);
	QCOMPARE(relayed.stream_id(), 23u);
}

void TestVideoCall::anOversizedVoicePacketCarriesNobodyElsesVoice() {
	// The UDP socket reads datagrams up to the video limit, longer than any voice packet. A voice packet that
	// long, sent to the server's loopback target, used to be accepted and fail to re-encode. A release build
	// then answered with whatever the server's shared encoder had built last - the previous speaker's voice,
	// from any channel - and a debug build stopped on an assertion.
	TestClient ivan;
	TestClient judy;

	QVERIFY(ivan.connectAndAuthenticate("ivan-oversized", m_port));
	QVERIFY(judy.connectAndAuthenticate("judy-speaker", m_port));

	// The server sends voice over UDP only to someone it has had voice from over UDP.
	ivan.sendVoice(1);
	judy.sendVoice(1);
	QThread::msleep(300);
	ivan.drainVoice(judy.session, 300);
	judy.drainVoice(ivan.session, 300);

	// Judy speaks, so the last packet the server built is hers, and then she is silent.
	for (std::uint64_t frame = 2; frame < 6; ++frame) {
		judy.sendVoice(frame);
	}
	QVERIFY2(ivan.drainVoice(judy.session, 800) >= 1, "judy's voice did not arrive in the first place");

	const std::vector< byte > oversized = handmadeVoice(1150, true);
	QVERIFY(oversized.size() > MAX_UDP_PACKET_SIZE);
	QVERIFY(oversized.size() + 4 + 1 <= MAX_MEDIA_DATAGRAM_SIZE);

	for (int i = 0; i < 5; ++i) {
		ivan.sendOnAudioChannel(oversized);
		QThread::msleep(40);
	}
	QCOMPARE(ivan.drainVoice(judy.session, 1000), 0);

	// The server is still up, and the loopback still works for a packet of an honest size.
	std::vector< byte > opus(40, 0x42);
	UDPAudioEncoder< Role::Client > encoder(CLIENT_PROTOCOL);
	AudioData echo;
	echo.payload         = { opus.data(), opus.size() };
	echo.frameNumber     = 7;
	echo.targetOrContext = ReservedTargetIDs::SERVER_LOOPBACK;
	ivan.sendOnAudioChannel(encoder.encodeAudioPacket(echo));
	QVERIFY2(ivan.drainVoice(ivan.session, 1000) >= 1, "an ordinary loopback packet was not echoed");
}

void TestVideoCall::aVoicePacketTooBigToRelayCarriesNobodyElsesVoice() {
	// Voice packets of up to 1024 bytes are accepted over UDP and through the TCP tunnel. One with no target
	// that is exactly that long grows by the sender's session when the server re-encodes it, so it no longer
	// fits. A release build used to relay that encoder's previous packet in its place, and a debug build
	// stopped on an assertion.
	TestClient kate;
	TestClient leo;
	TestClient mia;

	QVERIFY(kate.connectAndAuthenticate("kate-speaker", m_port));
	QVERIFY(leo.connectAndAuthenticate("leo-too-big", m_port));
	QVERIFY(mia.connectAndAuthenticate("mia-listener", m_port));

	mia.sendVoice(1);
	QThread::msleep(300);
	mia.drainVoice(kate.session, 300);

	std::vector< byte > tooBig;
	for (std::size_t opusBytes = 980; opusBytes < MAX_UDP_PACKET_SIZE; ++opusBytes) {
		std::vector< byte > candidate = handmadeVoice(opusBytes, false);

		if (candidate.size() == MAX_UDP_PACKET_SIZE) {
			tooBig = std::move(candidate);
			break;
		}
	}
	QVERIFY(!tooBig.empty());

	std::vector< byte > opus(40, 0x42);
	UDPAudioEncoder< Role::Client > encoder(CLIENT_PROTOCOL);
	AudioData voice;
	voice.payload       = { opus.data(), opus.size() };
	std::uint64_t frame = 1;

	// The server has one encoder for UDP and another for the tunnel. Each path is tried right after Kate has
	// spoken on it, so the last packet that path's encoder built is hers.
	QString leaked;
	for (const bool tunnel : { false, true }) {
		for (int i = 0; i < 4; ++i) {
			voice.frameNumber                    = frame++;
			const std::span< const byte > packet = encoder.encodeAudioPacket(voice);

			if (tunnel) {
				kate.sendOverTunnel(packet);
			} else {
				kate.sendOnAudioChannel(packet);
			}
		}
		QVERIFY2(mia.drainVoice(kate.session, 800) >= 1, "kate's voice did not arrive (has the server stopped?)");

		for (int i = 0; i < 5; ++i) {
			if (tunnel) {
				leo.sendOverTunnel(tooBig);
			} else {
				leo.sendOnAudioChannel(tooBig);
			}
			QThread::msleep(40);
		}
		leaked += QStringLiteral("%1 %2; ")
					  .arg(tunnel ? QStringLiteral("tunnel") : QStringLiteral("udp"))
					  .arg(mia.drainVoice(kate.session, 1000));
	}
	QCOMPARE(leaked, QStringLiteral("udp 0; tunnel 0; "));

	// The server is still up and relaying voice.
	kate.sendVoice(frame);
	QVERIFY2(mia.drainVoice(kate.session, 1000) >= 1, "the server stopped relaying voice");
}

void TestVideoCall::aSharerWhoDisconnectsMidStreamIsForgotten() {
	// When a user disconnects, the server deletes their stream announcements. The UDP thread looks streams up in
	// the same map for every video datagram it relays (videoStreamCarriesAudio), holding the voice-thread read
	// lock, so the delete has to hold the write lock like every other change to the map. It used to run just
	// after that lock was released: a data race on a std::map, which can crash the server. This drives that
	// moment, one sharer leaving while another's video is being relayed. The unlocked window was a few
	// microseconds, so this cannot promise to catch the old code; it checks that the relay and the
	// announcements come through the disconnect intact.
	TestClient yolanda;
	TestClient xavier;
	TestClient zack;

	QVERIFY(yolanda.connectAndAuthenticate("yolanda-sharing", m_port));
	QVERIFY(xavier.connectAndAuthenticate("xavier-leaving", m_port));
	QVERIFY(zack.connectAndAuthenticate("zack-watching", m_port));

	yolanda.establishUdpPath();
	xavier.establishUdpPath();
	zack.establishUdpPath();
	QThread::msleep(300);

	// Xavier announces first, so his entry is the root of the map once Yolanda's goes in beside it, and every
	// lookup of Yolanda's stream starts at the node his disconnect removes.
	MumbleProto::VideoState announcement;
	announcement.set_stream_id(0);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
	announcement.set_width(640);
	announcement.set_height(480);
	xavier.sendTcp(announcement, TCPMessageType::VideoState);
	QThread::msleep(100);
	yolanda.sendTcp(announcement, TCPMessageType::VideoState);

	MumbleProto::VideoSubscribe subscribe;
	subscribe.set_session(yolanda.session);
	subscribe.set_stream_id(0);
	subscribe.set_subscribe(true);
	zack.sendTcp(subscribe, TCPMessageType::VideoSubscribe);

	QByteArray body;
	QVERIFY2(zack.waitFor(TCPMessageType::VideoSubscribe, body), "the subscription was not confirmed");

	const std::vector< byte > payload(1500, 0x5A);
	std::uint64_t frame = 1;

	const auto sendFrames = [&](int count, int pauseMilliseconds = 2) {
		for (int i = 0; i < count; ++i, ++frame) {
			VideoUnitHeader header;
			header.streamID    = 0;
			header.frameNumber = frame;
			header.unitID      = static_cast< std::uint32_t >(frame);
			header.isKeyframe  = true;
			header.isFrameEnd  = true;
			header.width       = 640;
			header.height      = 480;

			VideoFragmenter fragmenter;
			if (!fragmenter.fragment(header, payload)) {
				return false;
			}

			for (const std::vector< byte > &packet : fragmenter.packets()) {
				std::vector< byte > datagram;
				if (!yolanda.video.encrypt(packet, datagram)) {
					return false;
				}

				yolanda.udp.writeDatagram(reinterpret_cast< const char * >(datagram.data()),
										  static_cast< qint64 >(datagram.size()), QHostAddress::LocalHost, m_port);
			}

			QThread::msleep(static_cast< unsigned long >(pauseMilliseconds));
		}

		return true;
	};

	VideoReassembler reassembler;
	VideoUnit unit;
	bool complete = false;

	QVERIFY(sendFrames(10));
	QVERIFY2(zack.drainVideo(reassembler, yolanda.session, unit, complete, 500) > 0,
			 "yolanda's video did not arrive in the first place");

	// Xavier leaves mid-stream, as abruptly as a dropped connection. Yolanda's video keeps coming until Zack is
	// told Xavier left, which the server sends just before it deletes his announcements, and for 200 frames
	// more. They go out in bursts with no pause, so the UDP thread has a backlog and is busy looking streams
	// up on both sides of the delete.
	xavier.tcp.abort();

	bool told = false;
	for (int i = 0; i < 500 && !told; ++i) {
		QVERIFY(sendFrames(20, 0));

		QByteArray body;
		MumbleProto::UserRemove removal;
		told = zack.waitFor(TCPMessageType::UserRemove, body, 1, 0)
			   && removal.ParseFromArray(body.constData(), static_cast< int >(body.size()))
			   && removal.session() == xavier.session;
	}
	QVERIFY2(told, "the server never said that xavier left");
	QVERIFY(sendFrames(200, 0));

	// And the relay still works: what piled up meanwhile is cleared, and fresh frames arrive.
	zack.drainVideo(reassembler, yolanda.session, unit, complete, 300);
	QVERIFY(sendFrames(10));
	QVERIFY2(zack.drainVideo(reassembler, yolanda.session, unit, complete, 1500) > 0,
			 "the server stopped relaying video");

	// And Xavier's stream is forgotten: a newcomer hears of Yolanda's and nothing else.
	TestClient wendy;
	QVERIFY(wendy.connectAndAuthenticate("wendy-later", m_port));

	std::set< unsigned int > announced;
	QByteArray state;

	while (wendy.waitFor(TCPMessageType::VideoState, state, 1000)) {
		MumbleProto::VideoState relayed;
		QVERIFY(relayed.ParseFromArray(state.constData(), static_cast< int >(state.size())));

		if (relayed.active()) {
			announced.insert(relayed.session());
		}
	}

	QVERIFY2(announced.count(yolanda.session) == 1, "the remaining stream was not announced");
	QVERIFY2(announced.count(xavier.session) == 0, "the departed sharer's stream was still announced");
}

void TestVideoCall::aRetransmissionRequestNamesEachFragmentOnce() {
	// A viewer asks for lost fragments of a stream again through the server, and the sender re-sends whatever
	// the request names, each fragment to every viewer. The server cut a request to MAX_VIDEO_NACK_UNITS units
	// and otherwise forwarded it as it came, so one datagram could name a fragment hundreds of times, or the
	// same unit again and again, or fragments no unit can have.
	TestClient sharer;
	TestClient viewer;

	QVERIFY(sharer.connectAndAuthenticate("sharer-nack", m_port));
	QVERIFY(viewer.connectAndAuthenticate("viewer-nack", m_port));

	sharer.establishUdpPath();
	viewer.establishUdpPath();
	QThread::msleep(300);

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(3);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Display);
	sharer.sendTcp(announcement, TCPMessageType::VideoState);

	QByteArray body;
	QVERIFY2(viewer.waitFor(TCPMessageType::VideoState, body), "the announcement was not relayed");

	MumbleProto::VideoSubscribe subscribe;
	subscribe.set_session(sharer.session);
	subscribe.set_stream_id(3);
	subscribe.set_subscribe(true);
	viewer.sendTcp(subscribe, TCPMessageType::VideoSubscribe);
	QVERIFY2(viewer.waitFor(TCPMessageType::VideoSubscribe, body), "the subscription was not confirmed");

	// First a request naming only a fragment no unit can have: there is nothing to forward.
	MumbleUDP::VideoNack impossible;
	impossible.set_sender_session(sharer.session);
	impossible.set_stream_id(3);
	MumbleUDP::VideoNack::Unit *nothing = impossible.add_units();
	nothing->set_frame_number(1);
	nothing->add_missing_indices(MAX_VIDEO_FRAGMENTS_PER_UNIT);
	QVERIFY(viewer.sendNack(impossible));

	// Then one naming fragment 7 of a unit 200 times over and fragment 5 once, and the same unit again. Not
	// fragment 0: a long run of zero bytes is what makes the video encryption flip a plaintext bit on purpose
	// (VideoCryptState::encrypt), which would change the request on its way.
	MumbleUDP::VideoNack repeated;
	repeated.set_sender_session(sharer.session);
	repeated.set_stream_id(3);
	MumbleUDP::VideoNack::Unit *unit = repeated.add_units();
	unit->set_frame_number(2);
	unit->set_unit_id(0);
	for (int i = 0; i < 200; ++i) {
		unit->add_missing_indices(7);
	}
	unit->add_missing_indices(5);
	MumbleUDP::VideoNack::Unit *again = repeated.add_units();
	again->set_frame_number(2);
	again->set_unit_id(0);
	again->add_missing_indices(9);
	QVERIFY(viewer.sendNack(repeated));

	const std::vector< MumbleUDP::VideoNack > forwarded = sharer.drainNacks(1500);

	QVERIFY2(forwarded.size() == 1, "a request naming nothing a unit can have was forwarded, or none was");
	QCOMPARE(forwarded[0].requester_session(), viewer.session);
	QCOMPARE(forwarded[0].units_size(), 1);

	const std::vector< std::uint32_t > indices(forwarded[0].units(0).missing_indices().begin(),
											   forwarded[0].units(0).missing_indices().end());

	QString got;
	for (const std::uint32_t index : indices) {
		got += QString::number(index) + QLatin1Char(' ');
	}
	QVERIFY2(indices == (std::vector< std::uint32_t >{ 5, 7 }),
			 qPrintable(QStringLiteral("forwarded for frame %1 unit %2, fragments: %3")
							.arg(forwarded[0].units(0).frame_number())
							.arg(forwarded[0].units(0).unit_id())
							.arg(got)));
}

void TestVideoCall::aResentFragmentReachesOnlyTheViewerWhoAsked() {
	// A sharer answers a viewer's retransmission request with fragments marked for that viewer
	// (Video.requester_session). The server used to relay every re-sent fragment to every viewer of the stream, so
	// one viewer's losses, or one viewer asking on purpose, cost all the others the same bytes again.
	TestClient sharer;
	TestClient asker;
	TestClient other;
	TestClient bystander;

	QVERIFY(sharer.connectAndAuthenticate("sharer-resend", m_port));
	QVERIFY(asker.connectAndAuthenticate("asker-resend", m_port));
	QVERIFY(other.connectAndAuthenticate("other-resend", m_port));
	QVERIFY(bystander.connectAndAuthenticate("bystander-resend", m_port));

	sharer.establishUdpPath();
	asker.establishUdpPath();
	other.establishUdpPath();
	bystander.establishUdpPath();
	QThread::msleep(300);

	constexpr std::uint32_t STREAM = 5;

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(STREAM);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Display);
	sharer.sendTcp(announcement, TCPMessageType::VideoState);

	for (TestClient *viewer : { &asker, &other }) {
		QByteArray body;
		QVERIFY2(viewer->waitFor(TCPMessageType::VideoState, body), "the announcement was not relayed");

		MumbleProto::VideoSubscribe subscribe;
		subscribe.set_session(sharer.session);
		subscribe.set_stream_id(STREAM);
		subscribe.set_subscribe(true);
		viewer->sendTcp(subscribe, TCPMessageType::VideoSubscribe);
		QVERIFY2(viewer->waitFor(TCPMessageType::VideoSubscribe, body), "the subscription was not confirmed");
	}

	// One single-fragment unit per frame, marked for @p requester when that is not 0.
	const auto sendUnit = [&](std::uint64_t frameNumber, std::uint32_t requester) {
		VideoUnitHeader header;
		header.streamID    = STREAM;
		header.frameNumber = frameNumber;
		header.isKeyframe  = true;
		header.isFrameEnd  = true;
		header.width       = 64;
		header.height      = 64;

		std::vector< byte > payload(300);
		for (std::size_t i = 0; i < payload.size(); ++i) {
			payload[i] = static_cast< byte >((i * 13 + frameNumber) & 0xFF);
		}

		VideoFragmenter fragmenter;
		QVERIFY(fragmenter.fragment(header, payload));
		QCOMPARE(fragmenter.packets().size(), static_cast< std::size_t >(1));

		std::vector< byte > packet = fragmenter.packets()[0];
		if (requester != 0) {
			QVERIFY(markVideoResend(packet, requester));
		}

		std::vector< byte > datagram;
		QVERIFY(sharer.video.encrypt(packet, datagram));
		sharer.udp.writeDatagram(reinterpret_cast< const char * >(datagram.data()),
								 static_cast< qint64 >(datagram.size()), QHostAddress::LocalHost, m_port);
	};

	const auto receivedBy = [&](TestClient &client, bool &complete) {
		VideoReassembler reassembler;
		VideoUnit unit;
		complete = false;
		return client.drainVideo(reassembler, sharer.session, unit, complete, 800);
	};

	bool complete = false;

	// An ordinary fragment reaches both viewers.
	sendUnit(1, 0);
	QCOMPARE(receivedBy(asker, complete), 1);
	QVERIFY(complete);
	QCOMPARE(receivedBy(other, complete), 1);

	// A re-send for the viewer who asked reaches that viewer, whole, and nobody else.
	sendUnit(2, asker.session);
	QCOMPARE(receivedBy(asker, complete), 1);
	QVERIFY2(complete, "the re-sent fragment did not reassemble");
	QVERIFY2(receivedBy(other, complete) == 0, "a fragment re-sent for one viewer reached another");

	// One marked for someone not receiving the stream reaches no one: the field cannot route a stream to a
	// session that is not subscribed to it.
	sendUnit(3, bystander.session);
	QVERIFY2(receivedBy(bystander, complete) == 0, "a re-send reached a session not subscribed to the stream");
	QVERIFY2(receivedBy(asker, complete) == 0, "a re-send marked for a non-subscriber reached a viewer");
	QVERIFY2(receivedBy(other, complete) == 0, "a re-send marked for a non-subscriber reached a viewer");
}

void TestVideoCall::aSharerWhoMayNoLongerShareIsForgotten() {
	// When a sharer loses the right to share - here by moving into a channel that denies it - the server's
	// router ends their streams. The server's own record of them, which it replays to everyone who connects or
	// changes channel, stayed behind: leftovers announced as live, and not counted by the router's limit of
	// streams per sender, so each round made room for that many new ones beside them.
	TestClient admin;
	QVERIFY2(admin.connectAndAuthenticate("SuperUser", m_port, SUPERUSER_PASSWORD), "SuperUser could not log in");

	// Nobody may share video in it.
	const unsigned int noVideo = admin.createChannelDenying("no-video", ACL_SHARE_VIDEO);
	QVERIFY2(noVideo != 0, "the channel was not created, or its ACL not set");

	TestClient alice;
	TestClient bob;
	TestClient dave;

	QVERIFY(alice.connectAndAuthenticate("alice-loses-share", m_port));
	QVERIFY(dave.connectAndAuthenticate("dave-in-root", m_port));
	QVERIFY(bob.connectAndAuthenticate("bob-in-no-video", m_port));
	QVERIFY(bob.moveTo(noVideo));

	const auto announce = [&](unsigned int streamID) {
		MumbleProto::VideoState state;
		state.set_stream_id(streamID);
		state.set_active(true);
		state.set_codec(MumbleProto::VideoState_Codec_VP8);
		state.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
		alice.sendTcp(state, TCPMessageType::VideoState);
	};

	announce(1);
	announce(2);

	std::set< unsigned int > daveSees = dave.liveStreamsOf(alice.session, {}, 1500);
	QVERIFY2(daveSees == (std::set< unsigned int >{ 1, 2 }), "alice's streams did not reach dave");

	// Into the channel where she may not share: her streams end for dave, who watched them in Root, and the
	// people she joins there are not offered them.
	QVERIFY(alice.moveTo(noVideo));

	daveSees = dave.liveStreamsOf(alice.session, daveSees, 1500);
	QVERIFY2(daveSees.empty(), "dave was not told alice's streams ended");

	const std::set< unsigned int > bobSees = bob.liveStreamsOf(alice.session, {}, 1500);
	QVERIFY2(bobSees.empty(), "streams alice may not share were announced where she cannot share them");

	// Back where she may share, she starts two new streams. The old ones stay gone.
	QVERIFY(alice.moveTo(0));
	announce(3);
	announce(4);

	daveSees = dave.liveStreamsOf(alice.session, daveSees, 1500);
	QVERIFY2(daveSees == (std::set< unsigned int >{ 3, 4 }), "streams that ended came back with alice");

	// And someone who connects now hears of those two and nothing else.
	TestClient erin;
	QVERIFY(erin.connectAndAuthenticate("erin-later", m_port));

	const std::set< unsigned int > erinSees = erin.liveStreamsOf(alice.session, {}, 1500);
	QVERIFY2(erinSees == (std::set< unsigned int >{ 3, 4 }), "a newcomer was told of streams that had ended");
}

void TestVideoCall::aSharerCannotStartStreamsWithoutLimit() {
	// Every start of a stream, and the end that follows it, goes to everyone who may see the sharer while the
	// server holds the lock voice is relayed under, so a client cycling stream ids as fast as it could send them
	// stuttered voice for the whole server. Starts are limited now: a burst far beyond what toggling a share
	// needs (aRapidlyToggledShareStillReachesViewers), then two a second, and the sharer is told when one is
	// refused.
	TestClient mallory;
	TestClient bob;
	QVERIFY(mallory.connectAndAuthenticate("mallory-cycling", m_port));
	QVERIFY(bob.connectAndAuthenticate("bob-cycled-at", m_port));

	const auto start = [&mallory](std::uint32_t streamID, bool thenEnd) {
		MumbleProto::VideoState on;
		on.set_stream_id(streamID);
		on.set_active(true);
		on.set_codec(MumbleProto::VideoState_Codec_VP8);
		on.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
		mallory.sendTcp(on, TCPMessageType::VideoState);

		if (thenEnd) {
			MumbleProto::VideoState off;
			off.set_stream_id(streamID);
			off.set_active(false);
			mallory.sendTcp(off, TCPMessageType::VideoState);
		}
	};

	// The stream ids bob is told have started, within @p milliseconds.
	const auto startsSeen = [&bob, &mallory](int milliseconds) {
		std::set< unsigned int > started;

		QElapsedTimer timer;
		timer.start();

		QByteArray body;
		while (timer.elapsed() < milliseconds
			   && bob.waitFor(TCPMessageType::VideoState, body, milliseconds - static_cast< int >(timer.elapsed()), 100)) {
			MumbleProto::VideoState state;
			if (state.ParseFromArray(body.constData(), static_cast< int >(body.size()))
				&& state.session() == mallory.session && state.active()) {
				started.insert(state.stream_id());
			}
		}

		return started;
	};

	for (std::uint32_t id = 5000; id < 5060; ++id) {
		start(id, true);
	}

	const std::set< unsigned int > started = startsSeen(2000);

	// Every start mallory was refused, she was told about.
	int refused = 0;
	QString otherDenial;
	QByteArray body;
	while (mallory.waitFor(TCPMessageType::PermissionDenied, body, 500)) {
		MumbleProto::PermissionDenied denial;
		if (!denial.ParseFromArray(body.constData(), static_cast< int >(body.size()))) {
			continue;
		}

		if (denial.type() == MumbleProto::PermissionDenied_DenyType_Text
			&& QString::fromStdString(denial.reason()).contains(QLatin1String("too many times"))) {
			refused++;
		} else {
			otherDenial = QStringLiteral("type %1: %2").arg(denial.type()).arg(QString::fromStdString(denial.reason()));
		}
	}

	QVERIFY2(started.size() >= 16 && started.size() <= 22 && otherDenial.isEmpty()
				 && started.size() + static_cast< std::size_t >(refused) == 60,
			 qPrintable(QStringLiteral("bob was told of %1 of 60 starts, mallory of %2 refused; other denial: %3")
							.arg(started.size())
							.arg(refused)
							.arg(otherDenial)));

	// A rate, not a fuse: two seconds on, a start goes through again.
	start(5100, false);
	QVERIFY2(startsSeen(2000).count(5100) == 1, "a start after a pause was refused");
}

void TestVideoCall::videoDenialsAreLoggedSparingly() {
	// Each video denial was also a line in the server's log, so a client announcing streams where it may not
	// share wrote to the log as fast as it could send. The denials are still answered every time; the log line
	// is written about once a second per user.
	TestClient admin;
	QVERIFY2(admin.connectAndAuthenticate("SuperUser", m_port, SUPERUSER_PASSWORD), "SuperUser could not log in");

	const unsigned int noVideo = admin.createChannelDenying("quiet-no-video", ACL_SHARE_VIDEO);
	QVERIFY2(noVideo != 0, "the channel was not created, or its ACL not set");

	TestClient mallory;
	QVERIFY(mallory.connectAndAuthenticate("mallory-denied", m_port));
	QVERIFY(mallory.moveTo(noVideo));

	for (std::uint32_t id = 0; id < 30; ++id) {
		MumbleProto::VideoState state;
		state.set_stream_id(id);
		state.set_active(true);
		state.set_codec(MumbleProto::VideoState_Codec_VP8);
		state.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
		mallory.sendTcp(state, TCPMessageType::VideoState);
	}

	int denials = 0;
	QByteArray body;
	while (mallory.waitFor(TCPMessageType::PermissionDenied, body, 1500)) {
		MumbleProto::PermissionDenied denial;
		if (denial.ParseFromArray(body.constData(), static_cast< int >(body.size()))
			&& denial.type() == MumbleProto::PermissionDenied_DenyType_Permission) {
			denials++;
		}
	}

	// Every start that got past the limit on starts (aSharerCannotStartStreamsWithoutLimit) was answered.
	QVERIFY2(denials >= 16, qPrintable(QStringLiteral("only %1 denials came back").arg(denials)));

	const int logged = serverLogLines({ QStringLiteral("mallory-denied"), QStringLiteral("not allowed to") });
	QVERIFY2(logged >= 1 && logged <= 5,
			 qPrintable(QStringLiteral("%1 lines in the log for %2 denials").arg(logged).arg(denials)));
}

void TestVideoCall::anUnsubscribeSaysNothingAboutAStream() {
	// An unsubscribe was answered before any permission check: accepted for a stream that existed, and refused
	// with a denial for one that did not. So anyone could learn whether a user was sharing, and on which stream
	// ids, from a channel they could not see into.
	TestClient admin;
	QVERIFY2(admin.connectAndAuthenticate("SuperUser", m_port, SUPERUSER_PASSWORD), "SuperUser could not log in");

	const unsigned int elsewhere = admin.createChannel("elsewhere-room");
	QVERIFY2(elsewhere != 0, "the channel was not created");

	TestClient alice;
	TestClient mallory;
	QVERIFY(alice.connectAndAuthenticate("alice-elsewhere", m_port));
	QVERIFY(mallory.connectAndAuthenticate("mallory-asking", m_port));
	QVERIFY(alice.moveTo(elsewhere));

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(61);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
	alice.sendTcp(announcement, TCPMessageType::VideoState);

	// The server takes one connection's messages in order, so the answer to this means the stream is announced.
	MumbleProto::Ping ping;
	ping.set_timestamp(1);
	alice.sendTcp(ping, TCPMessageType::Ping);

	QByteArray body;
	QVERIFY(alice.waitFor(TCPMessageType::Ping, body));

	// Mallory, in Root, may not watch alice. Her live stream 61 and stream 62, which she does not have, must get
	// the same answer.
	for (const std::uint32_t streamID : { 61u, 62u }) {
		MumbleProto::VideoSubscribe unsubscribe;
		unsubscribe.set_session(alice.session);
		unsubscribe.set_stream_id(streamID);
		unsubscribe.set_subscribe(false);
		mallory.sendTcp(unsubscribe, TCPMessageType::VideoSubscribe);

		std::vector< TCPMessageType > before;
		QVERIFY2(mallory.waitFor(TCPMessageType::VideoSubscribe, body, 5000, 200, &before),
				 "the unsubscribe was not answered");

		MumbleProto::VideoSubscribe reply;
		QVERIFY(reply.ParseFromArray(body.constData(), static_cast< int >(body.size())));
		QCOMPARE(reply.session(), alice.session);
		QCOMPARE(reply.stream_id(), streamID);
		QVERIFY(!reply.subscribe());

		QVERIFY2(std::find(before.begin(), before.end(), TCPMessageType::PermissionDenied) == before.end(),
				 qPrintable(QStringLiteral("withdrawing from stream %1 was answered with a denial").arg(streamID)));
	}
}

void TestVideoCall::aViewerGetsFreshKeysBeforeItsVideoSequenceRunsOut() {
	// Every datagram the server sends a viewer takes the next number of a 32-bit sequence, and the encryption
	// will not use a number twice, so at the end of it the viewer's video stopped until they reconnected. A
	// viewer sent a flood of video got there in hours. The server now gives the viewer new keys before the end.
	// This server does it after 200 datagrams, so that a test can see it.
	QProcess server;
	quint16 port = 0;
	const auto stop = qScopeGuard([&server] { stopServer(server); });
	QVERIFY2(startServer(server, port, QStringLiteral("rekey"), QStringLiteral("videorekeysequence=200\n")),
			 "the second server did not come up");

	TestClient alice;
	TestClient bob;
	QVERIFY(alice.connectAndAuthenticate("alice-rekey", port));
	QVERIFY(bob.connectAndAuthenticate("bob-rekey", port));

	alice.establishUdpPath();
	bob.establishUdpPath();
	QThread::msleep(300);

	MumbleProto::VideoState announcement;
	announcement.set_stream_id(0);
	announcement.set_active(true);
	announcement.set_codec(MumbleProto::VideoState_Codec_VP8);
	announcement.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
	alice.sendTcp(announcement, TCPMessageType::VideoState);

	QByteArray body;
	QVERIFY2(bob.waitFor(TCPMessageType::VideoState, body), "the announcement was not relayed");

	MumbleProto::VideoSubscribe subscribe;
	subscribe.set_session(alice.session);
	subscribe.set_stream_id(0);
	subscribe.set_subscribe(true);
	bob.sendTcp(subscribe, TCPMessageType::VideoSubscribe);
	QVERIFY2(bob.waitFor(TCPMessageType::VideoSubscribe, body), "the subscription was not confirmed");

	// One fragment per unit, so one datagram to bob each. Not zeros: see aRetransmissionRequestNamesEachFragmentOnce.
	const std::vector< byte > payload(100, 0x5A);
	std::uint64_t frame = 1;

	const auto sendUnits = [&](int count) {
		for (int i = 0; i < count; ++i, ++frame) {
			VideoUnitHeader header;
			header.streamID    = 0;
			header.frameNumber = frame;
			header.unitID      = 0;
			header.isKeyframe  = true;
			header.isFrameEnd  = true;

			VideoFragmenter fragmenter;
			std::vector< byte > datagram;

			if (!fragmenter.fragment(header, payload) || fragmenter.packets().size() != 1
				|| !alice.video.encrypt(fragmenter.packets().front(), datagram)) {
				return false;
			}

			alice.udp.writeDatagram(reinterpret_cast< const char * >(datagram.data()),
									static_cast< qint64 >(datagram.size()), QHostAddress::LocalHost, port);

			// Paced, so that loopback drops nothing.
			QThread::msleep(1);
		}

		return true;
	};

	// How many of the video datagrams reaching bob within @p milliseconds he can decrypt with the keys he has.
	const auto readable = [&bob](int milliseconds) {
		int count = 0;

		QElapsedTimer timer;
		timer.start();

		while (timer.elapsed() < milliseconds) {
			if (!bob.udp.waitForReadyRead(100)) {
				continue;
			}

			while (bob.udp.hasPendingDatagrams()) {
				std::vector< byte > buffer(MAX_MEDIA_DATAGRAM_SIZE);

				const qint64 read =
					bob.udp.readDatagram(reinterpret_cast< char * >(buffer.data()), static_cast< qint64 >(buffer.size()));

				if (read <= 0) {
					continue;
				}

				buffer.resize(static_cast< std::size_t >(read));

				std::vector< byte > plaintext;
				if (buffer[0] == MEDIA_CHANNEL_VIDEO && bob.video.decrypt(buffer, plaintext) == VideoCryptState::Result::Ok) {
					count++;
				}
			}
		}

		return count;
	};

	QVERIFY(sendUnits(150));
	const int before = readable(1000);
	QVERIFY2(before >= 140, qPrintable(QStringLiteral("bob could read %1 of the first 150 units").arg(before)));

	// Past 200: bob is given new keys. What the server sent him after the change and before he has them does not
	// decrypt, as with any key change.
	QVERIFY(sendUnits(100));
	readable(500);

	QVERIFY2(bob.waitFor(TCPMessageType::CryptSetup, body), "bob was not given new keys");

	MumbleProto::CryptSetup setup;
	QVERIFY(setup.ParseFromArray(body.constData(), static_cast< int >(body.size())));
	QVERIFY(setup.has_key() && setup.has_client_nonce() && setup.has_server_nonce());

	// With them, bob reads his video again.
	QVERIFY(sendUnits(20));
	const int after = readable(1000);
	QVERIFY2(after >= 18, qPrintable(QStringLiteral("bob could read %1 of 20 units under the new keys").arg(after)));

	// And what bob sends goes under the new keys too: a request for a lost fragment reaches alice.
	MumbleUDP::VideoNack nack;
	nack.set_sender_session(alice.session);
	nack.set_stream_id(0);
	MumbleUDP::VideoNack::Unit *unit = nack.add_units();
	unit->set_frame_number(frame - 1);
	unit->set_unit_id(0);
	unit->add_missing_indices(3);
	QVERIFY(bob.sendNack(nack));

	const std::vector< MumbleUDP::VideoNack > forwarded = alice.drainNacks(1500);
	QVERIFY2(forwarded.size() == 1, "bob's request under the new keys did not reach alice");
	QCOMPARE(forwarded[0].requester_session(), bob.session);
}

QTEST_MAIN(TestVideoCall)
#include "TestVideoCall.moc"
