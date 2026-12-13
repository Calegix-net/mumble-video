// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#include <QSslConfiguration>
#include <QtCore/QtGlobal>

#ifdef Q_OS_WIN
#	include "win.h"
#endif

#include "ServerHandler.h"

#include "AudioInput.h"
#include "AudioOutput.h"
#include "Cert.h"
#include "Connection.h"
#include "ControlFramer.h"
#include "Database.h"
#include "HostAddress.h"
#include "MainWindow.h"
#include "Net.h"
#include "NetworkConfig.h"
#include "OSInfo.h"
#include "PacketDataStream.h"
#include "ProtoUtils.h"
#include "RichTextEditor.h"
#include "SSL.h"
#include "ServerResolver.h"
#include "ServerResolverRecord.h"
#include "User.h"
#include "Utils.h"
#include "Global.h"

#include <QPainter>
#include <QtCore/QtEndian>
#include <QtGui/QImageReader>
#include <QtNetwork/QSslConfiguration>
#include <QtNetwork/QUdpSocket>

#include <openssl/crypto.h>

#include <cassert>
#include <chrono>
#include <span>
#include <utility>

#ifdef Q_OS_WIN
// <delayimp.h> is not protected with an include guard on MinGW, resulting in
// redefinitions if the PCH header is used.
// The workaround consists in including the header only if _DELAY_IMP_VER
// (defined in the header) is not defined.
#	ifndef _DELAY_IMP_VER
#		include <delayimp.h>
#	endif
#	include <qos2.h>
#	include <wincrypt.h>
#	include <winsock2.h>
#else
#	if defined(Q_OS_FREEBSD) || defined(Q_OS_OPENBSD)
#		include <netinet/in.h>
#	endif
#	include <netinet/ip.h>
#	include <sys/socket.h>
#endif

// Init ServerHandler::nextConnectionID
int ServerHandler::nextConnectionID = -1;
QMutex ServerHandler::nextConnectionIDMutex;

ServerHandlerMessageEvent::ServerHandlerMessageEvent(const QByteArray &msg, Mumble::Protocol::TCPMessageType type,
													 bool flush)
	: QEvent(static_cast< QEvent::Type >(SERVERSEND_EVENT)) {
	qbaMsg     = msg;
	this->type = type;
	bFlush     = flush;
}

#ifdef Q_OS_WIN
static HANDLE loadQoS() {
	HANDLE hQoS = nullptr;

	HRESULT hr = E_FAIL;

// We don't support delay-loading QoS on MinGW. Only enable it for MSVC.
#	ifdef _MSC_VER
	__try {
		hr = __HrLoadAllImportsForDll("qwave.dll");
	}

	__except (EXCEPTION_EXECUTE_HANDLER) {
		hr = E_FAIL;
	}
#	endif

	if (!SUCCEEDED(hr)) {
		qWarning("ServerHandler: Failed to load qWave.dll, no QoS available");
	} else {
		QOS_VERSION qvVer;
		qvVer.MajorVersion = 1;
		qvVer.MinorVersion = 0;

		if (!QOSCreateHandle(&qvVer, &hQoS)) {
			qWarning("ServerHandler: Failed to create QOS2 handle");
			hQoS = nullptr;
		} else {
			qWarning("ServerHandler: QOS2 loaded");
		}
	}
	return hQoS;
}
#endif

ServerHandler::ServerHandler() : database(new Database(QLatin1String("ServerHandler"))) {
	m_nackStats.enabled = !qEnvironmentVariableIsEmpty("MUMBLE_VIDEO_STATS");
	cConnection.reset();
	qusUdp                  = nullptr;
	bStrong                 = false;
	usPort                  = 0;
	bUdp                    = true;
	tConnectionTimeoutTimer = nullptr;
	m_version               = Version::UNKNOWN;
	iInFlightTCPPings       = 0;

	// assign connection ID
	{
		QMutexLocker lock(&nextConnectionIDMutex);
		nextConnectionID++;
		connectionID = nextConnectionID;
	}

	// Historically, the qWarning line below initialized OpenSSL for us.
	// It used to have this comment:
	//
	//     "For some strange reason, on Win32, we have to call
	//      supportsSsl before the cipher list is ready."
	//
	// Now, OpenSSL is initialized in main() via MumbleSSL::initialize(),
	// but since it's handy to have the OpenSSL version available, we
	// keep this one around as well.
	qWarning("OpenSSL Support: %d (%s)", QSslSocket::supportsSsl(), SSLeay_version(SSLEAY_VERSION));

	MumbleSSL::addSystemCA();

	{
		QList< QSslCipher > ciphers = MumbleSSL::ciphersFromOpenSSLCipherString(Global::get().s.qsSslCiphers);
		if (ciphers.isEmpty()) {
			qFatal("Invalid 'net/sslciphers' config option. Either the cipher string is invalid or none of the ciphers "
				   "are available:: \"%s\"",
				   qPrintable(Global::get().s.qsSslCiphers));
		}

		QSslConfiguration config = QSslConfiguration::defaultConfiguration();
		config.setCiphers(ciphers);
		QSslConfiguration::setDefaultConfiguration(config);

		QStringList pref;
		for (const QSslCipher &c : ciphers) {
			pref << c.name();
		}
		qWarning("ServerHandler: TLS cipher preference is \"%s\"", qPrintable(pref.join(QLatin1String(":"))));
	}

#ifdef Q_OS_WIN
	hQoS = loadQoS();
	if (hQoS)
		Connection::setQoS(hQoS);
#endif

	QObject::connect(this, &ServerHandler::pingRequested, this, &ServerHandler::sendPingInternal, Qt::QueuedConnection);
	QObject::connect(this, &ServerHandler::abortRequested, this, &ServerHandler::abortConnection);
}

ServerHandler::~ServerHandler() {
	wait();
	cConnection.reset();
#ifdef Q_OS_WIN
	if (hQoS) {
		QOSCloseHandle(hQoS);
		Connection::setQoS(nullptr);
	}
#endif
}

void ServerHandler::customEvent(QEvent *evt) {
	if (evt->type() != SERVERSEND_EVENT) {
		return;
	}

	ServerHandlerMessageEvent *shme = static_cast< ServerHandlerMessageEvent * >(evt);

	ConnectionPtr connection(cConnection);
	if (connection) {
		if (shme->qbaMsg.size() > 0) {
			connection->sendMessage(shme->qbaMsg);
			if (shme->bFlush) {
				connection->forceFlush();
			}
		}
	}
}

void ServerHandler::changeState(ServerHandlerState state) {
	if (isAborted()) {
		return;
	}

	m_state = state;

	if (isAborted()) {
		exit(0);
	}
}

void ServerHandler::abortConnection() {
	changeState(ServerHandlerState::Aborted);
}

bool ServerHandler::isAborted() {
	return m_state == ServerHandlerState::Aborted;
}

int ServerHandler::getConnectionID() const {
	return connectionID;
}

void ServerHandler::setProtocolVersion(Version::full_t version) {
	m_version = version;

	m_udpPingEncoder.setProtocolVersion(version);
	m_udpDecoder.setProtocolVersion(version);
	m_tcpTunnelDecoder.setProtocolVersion(version);
}

void ServerHandler::setMediaFraming(MediaFraming framing) {
	m_mediaFraming = framing;
}

ServerHandler::MediaFraming ServerHandler::mediaFraming() const {
	return m_mediaFraming;
}

void ServerHandler::udpReady() {
	while (qusUdp->hasPendingDatagrams()) {
		// Sized for the larger of the two media channels, since which one a datagram belongs to is only
		// known after it has been read.
		char encrypted[Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE];
		unsigned int buflen = static_cast< unsigned int >(qusUdp->pendingDatagramSize());

		if (buflen > Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE) {
			// Discard datagrams that exceed our buffer's size as we'd have to trim them down anyways and it is not very
			// likely that the data is valid in the trimmed down form.
			// As we're using a maxSize of 0 it is okay to pass nullptr as the data buffer. Qt's docs (5.15) ensures
			// that a maxSize of 0 means discarding the datagram.
			qusUdp->readDatagram(nullptr, 0);
			continue;
		}

		QHostAddress senderAddr;
		quint16 senderPort;
		qusUdp->readDatagram(encrypted, buflen, &senderAddr, &senderPort);

		if (!(HostAddress(senderAddr) == HostAddress(qhaRemote)) || (senderPort != usResolvedPort))
			continue;

		ConnectionPtr connection(cConnection);
		if (!connection)
			continue;

		// Whether the crypt states are keyed is checked where each is used, under qmUdp: the GUI thread keys
		// them (MainWindow::msgCryptSetup()).

		// Media datagrams from a server that speaks video carry their channel in the clear, because audio
		// and video hold separate crypt states and neither can be decrypted with the other's. Any other
		// server sends plain audio datagrams. See Feature in Mumble.proto.
		m_mediaDemux.setFraming(m_mediaFraming == MediaFraming::ChannelByte
									? Mumble::Protocol::MediaDemux::Framing::ChannelByte
									: Mumble::Protocol::MediaDemux::Framing::Plain);
		const Mumble::Protocol::MediaDatagram media = m_mediaDemux.classify(std::span< const Mumble::Protocol::byte >(
			reinterpret_cast< const Mumble::Protocol::byte * >(encrypted), buflen));

		if (media.channel == Mumble::Protocol::MediaChannel::Video) {
			handleVideoDatagram(media.datagram);

			continue;
		}

		if (media.channel != Mumble::Protocol::MediaChannel::Audio) {
			continue;
		}

		// Past the channel byte, if there is one, is what the audio crypt state expects.
		const unsigned char *audio = media.payload.data();
		buflen                     = static_cast< unsigned int >(media.payload.size());

		std::span< Mumble::Protocol::byte > buffer = m_udpDecoder.getBuffer();

		// The datagram was read into a buffer sized for video, which is larger than the decoder's. Decrypting
		// writes the whole plaintext before the tag is checked, so this has to hold before decrypt() is
		// called and has to hold in a release build, which an assert does not.
		if (!Mumble::Protocol::audioPayloadFits(buflen, buffer.size())) {
			continue;
		}

		{
			// Under qmUdp: the audio thread encrypts with this crypt state at the same time, and the GUI thread
			// replaces its key or IVs whenever the server re-keys. Unlocked, a re-key could land in the middle
			// of a decrypt.
			QMutexLocker qml(&qmUdp);

			if (!connection->csCrypt->isValid())
				continue;

			if (!connection->csCrypt->decrypt(audio, buffer.data(), buflen)) {
				if (connection->csCrypt->tLastGood.elapsed() > std::chrono::seconds(5)) {
					if (connection->csCrypt->tLastRequest.elapsed() > std::chrono::seconds(5)) {
						connection->csCrypt->tLastRequest.restart();
						// Goes over TCP (sendProtoMessage()), which does not take qmUdp.
						MumbleProto::CryptSetup mpcs;
						sendMessage(mpcs);
					}
				}
				continue;
			}
		}

		if (m_udpDecoder.decode(buffer.subspan(0, buflen - 4))) {
			switch (m_udpDecoder.getMessageType()) {
				case Mumble::Protocol::UDPMessageType::Ping: {
					const Mumble::Protocol::PingData pingData = m_udpDecoder.getPingData();

					accUDP(static_cast< double >(static_cast< std::uint64_t >(tTimestamp.elapsed().count())
												 - pingData.timestamp)
						   / 1000.0);

					break;
				}
				case Mumble::Protocol::UDPMessageType::Audio: {
					const Mumble::Protocol::AudioData audioData = m_udpDecoder.getAudioData();

					handleVoicePacket(audioData);
					break;
				};
				case Mumble::Protocol::UDPMessageType::Video: {
					// Unreachable: UDPDecoder::decode returns false for Video, so getMessageType() never
					// yields it. Asserted rather than logged so that a hostile server cannot drive log output
					// here. Video arrives on its own channel and is handled in handleVideoDatagram().
					assert(false);
					break;
				};
				case Mumble::Protocol::UDPMessageType::VideoNack: {
					// Unreachable for the same reason as Video: it travels only on the video channel, handled
					// in handleVideoDatagram(), and UDPDecoder::decode rejects it.
					assert(false);
					break;
				};
			}
		}
	}
}

void ServerHandler::handleVoicePacket(const Mumble::Protocol::AudioData &audioData) {
	if (audioData.usedCodec != Mumble::Protocol::AudioCodec::Opus) {
		qWarning("Dropping audio packet using invalid codec (not Opus): %d", static_cast< int >(audioData.usedCodec));
		return;
	}

	ClientUser *sender = ClientUser::get(audioData.senderSession);

	AudioOutputPtr ao = Global::get().ao;
	if (ao && sender
		&& !((audioData.targetOrContext == Mumble::Protocol::AudioContext::WHISPER) && Global::get().s.bWhisperFriends
			 && sender->qsFriendName.isEmpty())) {
		ao->addFrameToBuffer(sender, audioData);
	}
}

void ServerHandler::sendMessage(const unsigned char *data, int len, bool force) {
	QMutexLocker qml(&qmUdp);

	if (!qusUdp)
		return;

	ConnectionPtr connection(cConnection);
	if (!connection || !connection->csCrypt->isValid())
		return;

	// Nothing goes out on UDP before the server has said how it frames it; voice takes the tunnel meanwhile.
	const MediaFraming framing = m_mediaFraming;
	if (force && framing == MediaFraming::Undecided) {
		return;
	}

	if (!force && (NetworkConfig::TcpModeEnabled() || !bUdp || framing == MediaFraming::Undecided)) {
		QByteArray qba;

		qba.resize(len + static_cast< int >(Mumble::Protocol::CONTROL_HEADER_SIZE));
		unsigned char *uc = reinterpret_cast< unsigned char * >(qba.data());
		Mumble::Protocol::writeControlHeader(uc,
											 static_cast< std::uint16_t >(Mumble::Protocol::TCPMessageType::UDPTunnel),
											 static_cast< std::uint32_t >(len));
		memcpy(uc + Mumble::Protocol::CONTROL_HEADER_SIZE, data, static_cast< std::size_t >(len));

		QApplication::postEvent(this,
								new ServerHandlerMessageEvent(qba, Mumble::Protocol::TCPMessageType::UDPTunnel, true));
	} else {
		// One byte longer than the ciphertext: the audio channel byte goes in front of it. One buffer serves
		// every caller - the audio thread for voice, this handler's thread for pings - so it is only touched
		// here, under qmUdp. Resized before the lock, as it used to be, one caller could reallocate it while
		// another was still encrypting into it.
		static std::vector< unsigned char > crypto;
		crypto.resize(static_cast< std::size_t >(len + 5));

		const int channelBytes = framing == MediaFraming::ChannelByte ? 1 : 0;
		if (channelBytes > 0) {
			crypto[0] = Mumble::Protocol::MEDIA_CHANNEL_AUDIO;
		}

		if (!connection->csCrypt->encrypt(reinterpret_cast< const unsigned char * >(data), crypto.data() + channelBytes,
										  static_cast< unsigned int >(len))) {
			return;
		}
		qusUdp->writeDatagram(reinterpret_cast< const char * >(crypto.data()), len + 4 + channelBytes, qhaRemote,
							  usResolvedPort);
	}
}

void ServerHandler::sendVideoUnit(const Mumble::Protocol::VideoUnitHeader &header, const QByteArray &payload) {
	// Called on the GUI thread (the broadcasters live there), while qusUdp belongs to this handler's own
	// thread: the audio thread writes to it too, and a disconnect deletes it. Every touch of the socket and
	// of the address it sends to is therefore under qmUdp, exactly as in sendMessage(). The lock is taken per
	// datagram rather than per unit so a keyframe burst of hundreds of datagrams never holds voice up.
	ConnectionPtr connection(cConnection);

	if (!connection || !connection->videoCrypt.isValid()) {
		return;
	}

	if (!bUdp) {
		// The connection has fallen back to tunnelling audio over TCP, which means UDP is not getting
		// through. Video would fare no better and would crowd out the control channel trying.
		return;
	}

	const auto *begin = reinterpret_cast< const Mumble::Protocol::byte * >(payload.constData());

	// Sent without sender_session, which is the server's to stamp. Its room in each fragment is where a re-send
	// carries requester_session (Mumble::Protocol::markVideoResend), so a fragment of this client never lacks
	// it.
	Mumble::Protocol::VideoUnitHeader unsent = header;
	unsent.senderSession                     = 0;

	if (!m_videoFragmenter.fragment(
			unsent, std::span< const Mumble::Protocol::byte >(begin, static_cast< std::size_t >(payload.size())))) {
		// Only happens if the unit exceeds what a single unit may hold, which the encoder already avoids
		// by re-quantising. Dropping it here would be silent, so it is worth knowing about.
		qWarning("ServerHandler: Dropping oversized video unit of %lld bytes",
				 static_cast< long long >(payload.size()));

		return;
	}

	// Kept for a moment in case a receiver asks for some of it again - see resendVideoUnits().
	const std::uint64_t nowUsec = static_cast< std::uint64_t >(tTimestamp.elapsed().count());
	const SentUnitKey key{ header.streamID, header.frameNumber, header.unitID };

	SentUnit sent;
	sent.fragments = m_videoFragmenter.packets();
	sent.sentUsec  = nowUsec;
	for (const auto &fragment : sent.fragments) {
		sent.bytes += fragment.size();
	}

	const auto previous = m_sentHistory.find(key);
	if (previous != m_sentHistory.end()) {
		m_sentHistoryBytes -= previous->second.bytes;
		m_sentHistory.erase(previous);
	}
	m_sentHistoryBytes += sent.bytes;
	m_sentHistory.emplace(key, std::move(sent));
	m_sentOrder.push_back(key);

	while (!m_sentOrder.empty()) {
		const auto oldest = m_sentHistory.find(m_sentOrder.front());
		if (oldest != m_sentHistory.end()
			&& nowUsec - oldest->second.sentUsec < Mumble::Protocol::VIDEO_RESEND_HISTORY_USEC
			&& m_sentHistoryBytes <= Mumble::Protocol::VIDEO_RESEND_HISTORY_BYTES) {
			break;
		}
		if (oldest != m_sentHistory.end() && oldest->second.sentUsec <= nowUsec) {
			m_sentHistoryBytes -= oldest->second.bytes;
			m_sentHistory.erase(oldest);
		}
		m_sentOrder.pop_front();
	}

	for (const std::vector< Mumble::Protocol::byte > &packet : m_videoFragmenter.packets()) {
		if (!sendVideoPacket(packet)) {
			// Disconnected mid-unit; the rest of it has nowhere to go.
			return;
		}
	}
}

bool ServerHandler::sendVideoPacket(const std::vector< Mumble::Protocol::byte > &packet) {
	ConnectionPtr connection(cConnection);

	if (!connection || m_mediaFraming != MediaFraming::ChannelByte) {
		return false;
	}

	std::vector< Mumble::Protocol::byte > datagram;

	// Encrypted under the lock too: video goes out from the GUI thread and retransmission requests from this
	// handler's own thread, and the crypt state's sequence counter must not be advanced by both at once. It is
	// also re-keyed under it (MainWindow::msgCryptSetup()), so whether it is keyed is only asked in here.
	QMutexLocker qml(&qmUdp);

	if (!qusUdp || !connection->videoCrypt.isValid() || !connection->videoCrypt.encrypt(packet, datagram)) {
		return false;
	}

	qusUdp->writeDatagram(reinterpret_cast< const char * >(datagram.data()), static_cast< qint64 >(datagram.size()),
						  qhaRemote, usResolvedPort);

	return true;
}

void ServerHandler::resendVideoUnits(const MumbleUDP::VideoNack &received) {
	if (!bUdp) {
		return;
	}

	const std::uint64_t nowUsec = static_cast< std::uint64_t >(tTimestamp.elapsed().count());
	maybeLogNackStats(nowUsec);

	// Answered only in the shape a real receiver sends: each unit once, each fragment once (see
	// sanitizeVideoNack). A server of this release has already done this, but an older one forwards a request
	// as it came.
	MumbleUDP::VideoNack request = received;
	if (!Mumble::Protocol::sanitizeVideoNack(request)) {
		return;
	}
	const std::uint32_t requester = request.requester_session();

	// Each re-sent fragment names who asked for it, so that the server delivers it to that viewer alone rather
	// than to everyone watching. Built in this one buffer, which keeps its capacity across fragments.
	std::vector< Mumble::Protocol::byte > marked;

	for (const MumbleUDP::VideoNack::Unit &unit : request.units()) {
		const auto sent = m_sentHistory.find(SentUnitKey{ request.stream_id(), unit.frame_number(), unit.unit_id() });
		// The history is trimmed only when something new is sent, so while a stream is quiet a unit can stay
		// in it past VIDEO_RESEND_HISTORY_USEC. It counts as gone all the same, which is also what
		// VideoResendLimiter's count of answers per unit relies on.
		if (sent == m_sentHistory.end()
			|| nowUsec - sent->second.sentUsec > Mumble::Protocol::VIDEO_RESEND_HISTORY_USEC) {
			// Too old to be worth sending now anyway.
			++m_nackStats.unitsNoLongerHeld;
			continue;
		}
		if (!m_resendLimiter.admitUnit(requester, request.stream_id(), unit.frame_number(), unit.unit_id(),
									   nowUsec)) {
			// This requester has had this unit as often as any loss could need it.
			++m_nackStats.resendBudgetHit;
			continue;
		}
		++m_nackStats.requestsAnswered;

		const std::vector< std::vector< Mumble::Protocol::byte > > &fragments = sent->second.fragments;

		const auto resend = [&](std::size_t i) {
			const std::vector< Mumble::Protocol::byte > &fragment = fragments[i];
			if (!m_resendLimiter.spend(requester, fragment.size(), nowUsec)) {
				++m_nackStats.resendBudgetHit;
				return false;
			}
			marked.assign(fragment.begin(), fragment.end());
			// Unmarked only when there is no requester to name (a server predating requester_session), and
			// then it reaches every viewer, as every re-send used to.
			Mumble::Protocol::markVideoResend(marked, requester);
			if (!sendVideoPacket(marked)) {
				return false;
			}
			++m_nackStats.fragmentsResent;
			return true;
		};

		// Named by index: a unit of more than 64 fragments. Indices are checked, not trusted.
		if (unit.missing_indices_size() > 0) {
			for (std::uint32_t index : unit.missing_indices()) {
				if (index < fragments.size() && !resend(index)) {
					return;
				}
			}
			continue;
		}

		const std::uint64_t missing = unit.missing_fragments();
		for (std::size_t i = 0; i < fragments.size(); ++i) {
			if (missing != 0 && (i >= 64 || !(missing & (std::uint64_t{ 1 } << i)))) {
				continue;
			}
			if (!resend(i)) {
				return;
			}
		}
	}
}

void ServerHandler::sendVideoNack(const MumbleUDP::VideoNack &nack) {
	const std::vector< Mumble::Protocol::byte > packet = Mumble::Protocol::encodeVideoNackPacket(nack);
	if (packet.empty()) {
		return;
	}

	sendVideoPacket(packet);
}

void ServerHandler::requestVideoRetransmission(unsigned int senderSession, unsigned int streamID, quint64 frameNumber) {
	MumbleUDP::VideoNack nack;
	nack.set_sender_session(senderSession);
	nack.set_stream_id(streamID);

	MumbleUDP::VideoNack::Unit *unit = nack.add_units();
	unit->set_frame_number(frameNumber);
	unit->set_unit_id(0);
	// 0: the whole unit - nothing of it arrived, so which fragments it had is unknown here.
	unit->set_missing_fragments(0);

	++m_nackStats.wholeFramesRequested;
	sendVideoNack(nack);
}

void ServerHandler::requestVideoUnitsRetransmission(unsigned int senderSession, unsigned int streamID,
													quint64 frameNumber, const QList< unsigned int > &unitIDs) {
	if (unitIDs.isEmpty()) {
		return;
	}

	MumbleUDP::VideoNack nack;
	nack.set_sender_session(senderSession);
	nack.set_stream_id(streamID);

	for (const unsigned int unitID : unitIDs) {
		if (nack.units_size() >= Mumble::Protocol::MAX_VIDEO_NACK_UNITS) {
			break;
		}

		MumbleUDP::VideoNack::Unit *unit = nack.add_units();
		unit->set_frame_number(frameNumber);
		unit->set_unit_id(unitID);
		unit->set_missing_fragments(0);
	}

	m_nackStats.wholeFramesRequested += static_cast< std::uint64_t >(nack.units_size());
	sendVideoNack(nack);
}

void ServerHandler::maybeLogNackStats(std::uint64_t nowUsec) {
	std::uint64_t last = m_nackStats.lastLogUsec.load();
	// Called from both threads; whichever claims the slot logs it.
	if (!m_nackStats.enabled || nowUsec - last < 2000000
		|| !m_nackStats.lastLogUsec.compare_exchange_strong(last, nowUsec)) {
		return;
	}

	qInfo("VideoNackStats requestsSent=%llu unitsRequested=%llu wholeFramesRequested=%llu requestsAnswered=%llu "
		  "fragmentsResent=%llu unitsNoLongerHeld=%llu resendBudgetHit=%llu",
		  static_cast< unsigned long long >(m_nackStats.requestsSent.exchange(0)),
		  static_cast< unsigned long long >(m_nackStats.unitsRequested.exchange(0)),
		  static_cast< unsigned long long >(m_nackStats.wholeFramesRequested.exchange(0)),
		  static_cast< unsigned long long >(m_nackStats.requestsAnswered.exchange(0)),
		  static_cast< unsigned long long >(m_nackStats.fragmentsResent.exchange(0)),
		  static_cast< unsigned long long >(m_nackStats.unitsNoLongerHeld.exchange(0)),
		  static_cast< unsigned long long >(m_nackStats.resendBudgetHit.exchange(0)));
}

void ServerHandler::handleVideoDatagram(std::span< const Mumble::Protocol::byte > datagram) {
	ConnectionPtr connection(cConnection);

	if (!connection) {
		return;
	}

	const std::uint64_t nowUsec = static_cast< std::uint64_t >(tTimestamp.elapsed().count());

	Mumble::Protocol::VideoReceiveEvents events;
	{
		// receive() decrypts with videoCrypt, which the GUI thread encrypts with and re-keys
		// (MainWindow::msgCryptSetup()), both under qmUdp. Released before anything below sends, since
		// sendVideoPacket() takes it again.
		QMutexLocker qml(&qmUdp);

		// Nothing from a connection whose audio crypt state is not keyed yet, as before.
		if (!connection->csCrypt->isValid() || !connection->videoCrypt.isValid()) {
			return;
		}

		m_videoReceiver.receive(connection->videoCrypt, datagram, nowUsec, events);
	}

	if (events.collectedNacks) {
		maybeLogNackStats(nowUsec);
	}
	m_nackStats.unitsRequested += events.unitsRequested;
	for (const std::vector< Mumble::Protocol::byte > &packet : events.packetsToSend) {
		++m_nackStats.requestsSent;
		sendVideoPacket(packet);
	}

	for (const std::vector< Mumble::Protocol::byte > &nack : events.nacksForUs) {
		// A viewer asking for part of one of our streams again, forwarded by the server. Answered on the GUI
		// thread, which owns the history of what was sent.
		emit videoNackReceived(
			QByteArray(reinterpret_cast< const char * >(nack.data()), static_cast< int >(nack.size())));
	}

	for (const Mumble::Protocol::VideoUnit &unit : events.units) {
		const qint64 size = static_cast< qint64 >(unit.payload.size()) + QUEUED_VIDEO_UNIT_OVERHEAD;

		if (m_queuedVideoBytes->load() + size > MAX_QUEUED_VIDEO_BYTES) {
			// The GUI thread is not keeping up. To the viewer this unit was lost, and is recovered the
			// way a lost one is.
			continue;
		}
		m_queuedVideoBytes->fetch_add(size);

		emit videoUnitReceived(
			unit.header.senderSession, unit.header.streamID, unit.header.frameNumber, unit.header.isKeyframe,
			unit.header.x, unit.header.y,
			QByteArray(reinterpret_cast< const char * >(unit.payload.data()), static_cast< int >(unit.payload.size())),
			unit.header.captureTimestampUsec);

		// Posted to the same thread after the unit, and events to one thread are delivered in order, so
		// this runs once the unit has been handed over.
		QMetaObject::invokeMethod(
			QCoreApplication::instance(), [queued = m_queuedVideoBytes, size]() { queued->fetch_sub(size); },
			Qt::QueuedConnection);
	}
}

void ServerHandler::removeVideoSender(unsigned int senderSession) {
	QMetaObject::invokeMethod(
		this, [this, senderSession]() { m_videoReceiver.removeSender(senderSession); }, Qt::QueuedConnection);
}

void ServerHandler::sendProtoMessage(const ::google::protobuf::Message &msg, Mumble::Protocol::TCPMessageType type) {
	QByteArray qba;

	if (QThread::currentThread() != thread()) {
		Connection::messageToNetwork(msg, type, qba);
		ServerHandlerMessageEvent *shme = new ServerHandlerMessageEvent(qba, type, false);
		QApplication::postEvent(this, shme);
	} else {
		ConnectionPtr connection(cConnection);
		if (!connection)
			return;

		connection->sendMessage(msg, type, qba);
	}
}

bool ServerHandler::isConnected() const {
	// If the digest isn't empty, then we are currently connected to a server (the digest being a hash
	// of the server's certificate)
	return !qbaDigest.isEmpty();
}

bool ServerHandler::hasSynchronized() const {
	return serverSynchronized;
}

void ServerHandler::setServerSynchronized(bool synchronized) {
	serverSynchronized = synchronized;
}

void ServerHandler::hostnameResolved() {
	ServerResolver *sr                    = qobject_cast< ServerResolver * >(QObject::sender());
	QList< ServerResolverRecord > records = sr->records();

	// Exit the ServerHandler thread's event loop with an
	// error code in case our hostname lookup failed.
	if (records.isEmpty()) {
		qWarning("ServerHandler: DNS: '%s' (port %u) resolved to no records", qPrintable(qsHostName),
				 static_cast< unsigned >(usPort));
		exit(-1);
		return;
	}

	// Create the list of target host:port pairs
	// that the ServerHandler should try to connect to.
	QList< ServerAddress > ql;
	QHash< ServerAddress, QString > qh;
	for (ServerResolverRecord &record : records) {
		for (const HostAddress &addr : record.addresses()) {
			auto sa = ServerAddress(addr, record.port());
			ql.append(sa);
			qh[sa] = record.hostname();
			// Debug trail for "why did it dial that address": which name produced which address.
			qWarning("ServerHandler: DNS: requested '%s' -> record '%s' -> %s:%u", qPrintable(qsHostName),
					 qPrintable(record.hostname()), qPrintable(addr.toString()),
					 static_cast< unsigned >(record.port()));
		}
	}
	qlAddresses = ql;
	qhHostnames = qh;

	// Exit the event loop with 'success' status code,
	// to continue connecting to the server.
	exit(0);
}

void ServerHandler::run() {
	// Resolve the hostname...

	changeState(ServerHandlerState::DNSQuery);

	{
		ServerResolver sr;
		QObject::connect(&sr, &ServerResolver::resolved, this, &ServerHandler::hostnameResolved);
		sr.resolve(qsHostName, usPort);
		int ret = exec();
		if (ret < 0) {
			qWarning("ServerHandler: failed to resolve hostname");
			changeState(ServerHandlerState::DNSFailed);
			emit error(QAbstractSocket::HostNotFoundError, tr("Unable to resolve hostname"));
			return;
		}
		changeState(ServerHandlerState::DNSResolved);
	}

	if (isAborted()) {
		// Connection aborted during DNS resolve...
		return;
	}

	QList< ServerAddress > targetAddresses(qlAddresses);
	bool shouldTryNextTargetServer = true;
	do {
		saTargetServer = qlAddresses.takeFirst();

		qWarning("ServerHandler: connecting to %s:%u (name '%s'), %lld more address(es) queued",
				 qPrintable(saTargetServer.host.toString()), static_cast< unsigned >(saTargetServer.port),
				 qPrintable(qhHostnames.value(saTargetServer)), static_cast< long long >(qlAddresses.size()));

		tConnectionTimeoutTimer = nullptr;
		qbaDigest               = QByteArray();
		bStrong                 = true;
		qtsSock                 = new QSslSocket(this);
		qtsSock->setPeerVerifyName(qhHostnames[saTargetServer]);

		if (!Global::get().s.bSuppressIdentity && CertWizard::validateCert(Global::get().s.kpCertificate)) {
			qtsSock->setPrivateKey(Global::get().s.kpCertificate.second);
			qtsSock->setLocalCertificate(Global::get().s.kpCertificate.first.at(0));
			QSslConfiguration config       = qtsSock->sslConfiguration();
			QList< QSslCertificate > certs = config.caCertificates();
			certs << Global::get().s.kpCertificate.first;
			config.setCaCertificates(certs);
			qtsSock->setSslConfiguration(config);
		}

		{
			ConnectionPtr connection(new Connection(this, qtsSock));
			cConnection = connection;

			// Technically it isn't necessary to reset this flag here since a ServerHandler will not be used
			// for multiple connections in a row but just in case that at some point it will, we'll reset the
			// flag here.
			serverSynchronized = false;

			qlErrors.clear();
			qscCert.clear();

			QObject::connect(qtsSock, &QSslSocket::encrypted, this, &ServerHandler::serverConnectionConnected);
			QObject::connect(qtsSock, &QSslSocket::stateChanged, this, &ServerHandler::serverConnectionStateChanged);
			QObject::connect(connection.get(), &Connection::connectionClosed, this,
							 &ServerHandler::serverConnectionClosed);
			QObject::connect(connection.get(), &Connection::message, this, &ServerHandler::message);
			QObject::connect(connection.get(), &Connection::handleSslErrors, this, &ServerHandler::setSslErrors);
		}
		bUdp = false;

#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
		qtsSock->setProtocol(QSsl::TlsV1_2OrLater);
#else
		qtsSock->setProtocol(QSsl::TlsV1_0OrLater);
#endif

		qtsSock->connectToHost(saTargetServer.host.toAddress(), saTargetServer.port);

		tTimestamp.restart();

		// Setup ping timer;
		QTimer *ticker = new QTimer(this);
		QObject::connect(ticker, &QTimer::timeout, this, &ServerHandler::sendPing);
		ticker->start(Global::get().s.iPingIntervalMsec);

		Global::get().mw->rtLast = MumbleProto::Reject_RejectType_None;

		accUDP = accTCP = accClean;

		m_version   = Version::UNKNOWN;
		qsRelease   = QString();
		qsOS        = QString();
		qsOSVersion = QString();

		changeState(ServerHandlerState::AwaitingConnection);
		int ret = exec();
		if (ret == -2) {
			shouldTryNextTargetServer = true;
		} else {
			shouldTryNextTargetServer = false;
		}
		changeState(ServerHandlerState::Disconnecting);

		if (qusUdp) {
			QMutexLocker qml(&qmUdp);

#ifdef Q_OS_WIN
			if (hQoS) {
				if (!QOSRemoveSocketFromFlow(hQoS, 0, dwFlowUDP, 0)) {
					qWarning("ServerHandler: Failed to remove UDP from QoS. QOSRemoveSocketFromFlow() failed with "
							 "error %lu!",
							 GetLastError());
				}

				dwFlowUDP = 0;
			}
#endif
			delete qusUdp;
			qusUdp = nullptr;
		}

		ticker->stop();

		ConnectionPtr cptr(cConnection);
		if (cptr) {
			cptr->disconnectSocket(true);
		}

		cConnection.reset();
		while (cptr.use_count() > 1) {
			msleep(100);
		}
		delete qtsSock;
		delete tConnectionTimeoutTimer;
	} while (shouldTryNextTargetServer && !qlAddresses.isEmpty());
}

#ifdef Q_OS_WIN
extern DWORD WinVerifySslCert(const QByteArray &cert);
#endif

void ServerHandler::setSslErrors(const QList< QSslError > &errors) {
	ConnectionPtr connection(cConnection);
	if (!connection)
		return;

	qscCert                      = connection->peerCertificateChain();
	QList< QSslError > newErrors = errors;

#ifdef Q_OS_WIN
	bool bRevalidate = false;
	QList< QSslError > errorsToRemove;
	for (const QSslError &e : errors) {
		switch (e.error()) {
			case QSslError::UnableToGetLocalIssuerCertificate:
			case QSslError::SelfSignedCertificateInChain:
				bRevalidate = true;
				errorsToRemove << e;
				break;
			default:
				break;
		}
	}

	if (bRevalidate) {
		QByteArray der    = qscCert.first().toDer();
		DWORD errorStatus = WinVerifySslCert(der);
		if (errorStatus == CERT_TRUST_NO_ERROR) {
			for (const QSslError &e : errorsToRemove) {
				newErrors.removeOne(e);
			}
		}
		if (newErrors.isEmpty()) {
			connection->proceedAnyway();
			return;
		}
	}
#endif

	bStrong = false;
	if ((qscCert.size() > 0)
		&& (QString::fromLatin1(qscCert.at(0).digest(QCryptographicHash::Sha1).toHex())
			== database->getDigest(qsHostName, usPort)))
		connection->proceedAnyway();
	else
		qlErrors = newErrors;
}

void ServerHandler::sendPing() {
	emit pingRequested();
}

void ServerHandler::sendPingInternal() {
	ConnectionPtr connection(cConnection);
	if (!connection)
		return;

	if (qtsSock->state() != QAbstractSocket::ConnectedState) {
		return;
	}

	// Ensure the TLS handshake has completed before sending pings.
	if (!qtsSock->isEncrypted()) {
		return;
	}

	if (Global::get().s.iMaxInFlightTCPPings > 0 && iInFlightTCPPings >= Global::get().s.iMaxInFlightTCPPings) {
		serverConnectionClosed(QAbstractSocket::UnknownSocketError, tr("Server is not responding to TCP pings"));
		return;
	}

	quint64 t = static_cast< quint64 >(tTimestamp.elapsed().count());

	if (qusUdp) {
		Mumble::Protocol::PingData pingData;
		pingData.timestamp                    = t;
		pingData.requestAdditionalInformation = false;

		m_udpPingEncoder.setProtocolVersion(m_version);
		std::span< const Mumble::Protocol::byte > encodedPacket = m_udpPingEncoder.encodePingPacket(pingData);

		sendMessage(encodedPacket.data(), static_cast< int >(encodedPacket.size()), true);
	}

	MumbleProto::Ping mpp;

	mpp.set_timestamp(t);
	mpp.set_good(connection->csCrypt->m_statsLocal.good);
	mpp.set_late(connection->csCrypt->m_statsLocal.late);
	mpp.set_lost(connection->csCrypt->m_statsLocal.lost);
	mpp.set_resync(connection->csCrypt->m_statsLocal.resync);


	if (boost::accumulators::count(accUDP)) {
		mpp.set_udp_ping_avg(static_cast< float >(boost::accumulators::mean(accUDP)));
		mpp.set_udp_ping_var(static_cast< float >(boost::accumulators::variance(accUDP)));
	}
	mpp.set_udp_packets(static_cast< unsigned int >(boost::accumulators::count(accUDP)));

	if (boost::accumulators::count(accTCP)) {
		mpp.set_tcp_ping_avg(static_cast< float >(boost::accumulators::mean(accTCP)));
		mpp.set_tcp_ping_var(static_cast< float >(boost::accumulators::variance(accTCP)));
	}
	mpp.set_tcp_packets(static_cast< unsigned int >(boost::accumulators::count(accTCP)));

	sendMessage(mpp);

	iInFlightTCPPings += 1;
}

void ServerHandler::message(Mumble::Protocol::TCPMessageType type, const QByteArray &qbaMsg) {
	const char *ptr = qbaMsg.constData();
	if (type == Mumble::Protocol::TCPMessageType::UDPTunnel) {
		// audio tunneled through tcp.
		// since it could happen that we are receiving udp and tcp messages at the same time (e.g. the server used to
		// send us packages via TCP but has now switched to UDP again and the first UDP packages arrive at the same time
		// as the last TCP ones), we want to use a dedicated decoder for this (to make sure there is no concurrent
		// access to the decoder's internal buffer).
		// Note: only audio is handled here. Video is never tunnelled over TCP: sendVideoUnit() stops
		// sending it once the connection has fallen back to the tunnel, and the server relays it only
		// over UDP.
		if (m_tcpTunnelDecoder.decode(
				{ reinterpret_cast< const Mumble::Protocol::byte * >(ptr), static_cast< std::size_t >(qbaMsg.size()) })
			&& m_tcpTunnelDecoder.getMessageType() == Mumble::Protocol::UDPMessageType::Audio) {
			handleVoicePacket(m_tcpTunnelDecoder.getAudioData());
		}
	} else if (type == Mumble::Protocol::TCPMessageType::Ping) {
		MumbleProto::Ping msg;
		if (msg.ParseFromArray(qbaMsg.constData(), static_cast< int >(qbaMsg.size()))) {
			ConnectionPtr connection(cConnection);
			if (!connection)
				return;

			// Reset in-flight TCP ping counter to 0.
			// We've received a ping. That means the
			// connection is still OK.
			iInFlightTCPPings = 0;

			connection->csCrypt->m_statsRemote.good   = msg.good();
			connection->csCrypt->m_statsRemote.late   = msg.late();
			connection->csCrypt->m_statsRemote.lost   = msg.lost();
			connection->csCrypt->m_statsRemote.resync = msg.resync();
			accTCP(static_cast< double >(static_cast< std::uint64_t >(tTimestamp.elapsed().count()) - msg.timestamp())
				   / 1000.0);

			if (((connection->csCrypt->m_statsRemote.good == 0) || (connection->csCrypt->m_statsLocal.good == 0))
				&& bUdp && (tTimestamp.elapsed() > std::chrono::seconds(20))) {
				bUdp = false;
				if (!NetworkConfig::TcpModeEnabled()) {
					if ((connection->csCrypt->m_statsRemote.good == 0) && (connection->csCrypt->m_statsLocal.good == 0))
						Global::get().mw->msgBox(
							tr("UDP packets cannot be sent to or received from the server. Switching to TCP mode."));
					else if (connection->csCrypt->m_statsRemote.good == 0)
						Global::get().mw->msgBox(
							tr("UDP packets cannot be sent to the server. Switching to TCP mode."));
					else
						Global::get().mw->msgBox(
							tr("UDP packets cannot be received from the server. Switching to TCP mode."));

					database->setUdp(qbaDigest, false);
				}
			} else if (!bUdp && (connection->csCrypt->m_statsRemote.good > 3)
					   && (connection->csCrypt->m_statsLocal.good > 3)) {
				bUdp = true;
				if (!NetworkConfig::TcpModeEnabled()) {
					Global::get().mw->msgBox(
						tr("UDP packets can be sent to and received from the server. Switching back to UDP mode."));

					database->setUdp(qbaDigest, true);
				}
			}
		}
	} else {
		ServerHandlerMessageEvent *shme = new ServerHandlerMessageEvent(qbaMsg, type, false);
		QApplication::postEvent(Global::get().mw, shme);
	}
}

void ServerHandler::disconnect() {
	// Change the state of this connection to "aborted", but use the thread of
	// the event loop.
	emit abortRequested();
}

void ServerHandler::serverConnectionClosed(QAbstractSocket::SocketError err, const QString &reason) {
	changeState(ServerHandlerState::ConnectionOver);

	Connection *c = cConnection.get();
	if (!c) {
		return;
	}

	if (c->bDisconnectedEmitted) {
		return;
	}

	c->bDisconnectedEmitted = true;

	AudioOutputPtr ao = Global::get().ao;
	if (ao)
		ao->wipe();

	// Try next server in the list if possible.
	// Otherwise, emit disconnect and exit with
	// a normal status code.
	if (!qlAddresses.isEmpty()) {
		if (err == QAbstractSocket::ConnectionRefusedError || err == QAbstractSocket::SocketTimeoutError) {
			qWarning("ServerHandler: connection attempt to %s:%i (name '%s') failed: %s (%li); trying next server....",
					 qPrintable(saTargetServer.host.toString()), static_cast< int >(saTargetServer.port),
					 qPrintable(qhHostnames.value(saTargetServer)), qPrintable(reason), static_cast< long >(err));
			exit(-2);
			return;
		}
	}

	// Having 2 signals here that basically fire at the same time is wanted behavior!
	// See the documentation of "aboutToDisconnect" for an explanation.
	emit aboutToDisconnect(err, reason);
	emit disconnected(err, reason);

	exit(0);
}

void ServerHandler::serverConnectionTimeoutOnConnect() {
	ConnectionPtr connection(cConnection);
	if (connection) {
		connection->disconnectSocket(true);
	}

	serverConnectionClosed(QAbstractSocket::SocketTimeoutError, tr("Connection timed out"));
}

void ServerHandler::serverConnectionStateChanged(QAbstractSocket::SocketState state) {
	if (state == QAbstractSocket::ConnectingState) {
		// Start timer for connection timeout during connect after resolving is completed
		tConnectionTimeoutTimer = new QTimer();
		QObject::connect(tConnectionTimeoutTimer, &QTimer::timeout, this,
						 &ServerHandler::serverConnectionTimeoutOnConnect);
		tConnectionTimeoutTimer->setSingleShot(true);
		tConnectionTimeoutTimer->start(Global::get().s.iConnectionTimeoutDurationMsec);
	} else if (state == QAbstractSocket::ConnectedState) {
		// Start TLS handshake
		changeState(ServerHandlerState::TLSHandshake);
		qtsSock->startClientEncryption();
	}
}

void ServerHandler::serverConnectionConnected() {
	ConnectionPtr connection(cConnection);
	if (!connection) {
		return;
	}

	// The ephemeralServerKey property is only a non-null key, if forward secrecy is used.
	// See also https://doc.qt.io/qt-5/qsslconfiguration.html#ephemeralServerKey
	connectionUsesPerfectForwardSecrecy = !qtsSock->sslConfiguration().ephemeralServerKey().isNull();

	iInFlightTCPPings = 0;

	tConnectionTimeoutTimer->stop();

	if (Global::get().s.bQoS) {
		connection->setToS();
	}

	qscCert   = connection->peerCertificateChain();
	qscCipher = connection->sessionCipher();

	if (!qscCert.isEmpty()) {
		// Get the server's immediate SSL certificate
		const QSslCertificate &qsc = qscCert.first();
		qbaDigest                  = sha1(qsc.publicKey().toDer());
		bUdp                       = database->getUdp(qbaDigest);
		m_mediaFraming             = MediaFraming::Undecided;
	} else {
		// Shouldn't reach this
		qCritical("Server must have a certificate. Dropping connection");
		disconnect();
		return;
	}

	changeState(ServerHandlerState::ConnectionEstablished);

	MumbleProto::Version mpv;
	mpv.set_release(u8(Version::getRelease()));
	MumbleProto::setVersion(mpv, Version::get());

	if (!Global::get().s.bHideOS) {
		mpv.set_os(u8(OSInfo::getOS()));
		mpv.set_os_version(u8(OSInfo::getOSDisplayableVersion()));
	}

	sendMessage(mpv);

	MumbleProto::Authenticate mpa;
	mpa.set_username(u8(qsUserName));
	mpa.set_password(u8(qsPassword));

	QStringList tokens = database->getTokens(qbaDigest);
	for (const QString &qs : tokens) {
		mpa.add_tokens(u8(qs));
	}

	mpa.set_opus(true);
	// Also what has the server frame this connection's UDP for video - see Feature in Mumble.proto.
	mpa.add_features(MumbleProto::FEATURE_VIDEO);
	sendMessage(mpa);

	{
		QMutexLocker qml(&qmUdp);

		qhaRemote      = connection->peerAddress();
		qhaLocal       = connection->localAddress();
		usResolvedPort = connection->peerPort();
		if (qhaLocal.isNull()) {
			qFatal("ServerHandler: qhaLocal is unexpectedly a null addr");
		}

		qusUdp = new QUdpSocket(this);
		if (!qusUdp) {
			qFatal("ServerHandler: qusUdp is unexpectedly a null addr");
		}
		if (Global::get().s.bUdpForceTcpAddr) {
			qusUdp->bind(qhaLocal, 0);
		} else {
			if (qhaRemote.protocol() == QAbstractSocket::IPv6Protocol) {
				qusUdp->bind(QHostAddress(QHostAddress::AnyIPv6), 0);
			} else {
				qusUdp->bind(QHostAddress(QHostAddress::Any), 0);
			}
		}

		// Video is the reason for both of these: a screen share's tiles for one frame - up to
		// TiledImageEncoder::MAX_UNITS_PER_FRAME units, each a dozen or so datagrams - are written in
		// one go on the sending side and land in one go on the receiving side, and the platform default
		// buffers (a couple of hundred kilobytes) are sized for voice. What overflows them is dropped
		// silently, and for TiledImage a dropped tile is a black rectangle until the next refresh. Best
		// effort: the kernel may cap these (net.core.rmem_max on Linux), which is still no worse than
		// before.
		qusUdp->setSocketOption(QAbstractSocket::ReceiveBufferSizeSocketOption, VIDEO_UDP_BUFFER_BYTES);
		qusUdp->setSocketOption(QAbstractSocket::SendBufferSizeSocketOption, VIDEO_UDP_BUFFER_BYTES);
#ifdef Q_OS_WIN
		// Qt (6.10/6.11) silently leaves SO_SNDBUF at the Windows default of 64 KB for a UDP socket while
		// applying the receive size just fine; setting it directly works.
		{
			const int sendBufferBytes = VIDEO_UDP_BUFFER_BYTES;
			if (setsockopt(static_cast< SOCKET >(qusUdp->socketDescriptor()), SOL_SOCKET, SO_SNDBUF,
						   reinterpret_cast< const char * >(&sendBufferBytes), sizeof(sendBufferBytes))
				!= 0) {
				qWarning("ServerHandler: Failed to set the UDP send buffer size: %d", WSAGetLastError());
			}
		}
#endif
		// The request silently succeeds even when the kernel caps it, and on a stock Linux box it
		// is capped to ~416 KB: a keyframe burst then overflows the receive buffer and every lost
		// tile is a black rectangle until the next refresh. Read the effective sizes back so the
		// cap shows up in the log instead of on the screen. Linux reports twice the effective size.
		for (const auto &[opt, name] :
			 { std::pair{ QAbstractSocket::ReceiveBufferSizeSocketOption, "receive" },
			   std::pair{ QAbstractSocket::SendBufferSizeSocketOption, "send" } }) {
			const int got = qusUdp->socketOption(opt).toInt();
			if (got > 0 && got < VIDEO_UDP_BUFFER_BYTES) {
				// What it holds, not what the kernel reports: Linux returns twice the usable size, so the
				// old message named a figure double the truth. The comparison is against the request, so
				// it is unaffected either way.
#ifdef Q_OS_LINUX
				const int effective = got / 2;
#else
				const int effective = got;
#endif
				qWarning("ServerHandler: UDP %s buffer for video holds %d bytes, wanted %d (raise "
						 "net.core.rmem_max/wmem_max on Linux); bursts of tiles may be dropped",
						 name, effective, VIDEO_UDP_BUFFER_BYTES);
			}
		}

		QObject::connect(qusUdp, &QUdpSocket::readyRead, this, &ServerHandler::udpReady);

		if (Global::get().s.bQoS) {
#if defined(Q_OS_UNIX)
			int val = 0xe0;
			if (setsockopt(static_cast< int >(qusUdp->socketDescriptor()), IPPROTO_IP, IP_TOS, &val, sizeof(val))) {
				val = 0x80;
				if (setsockopt(static_cast< int >(qusUdp->socketDescriptor()), IPPROTO_IP, IP_TOS, &val, sizeof(val)))
					qWarning("ServerHandler: Failed to set TOS for UDP Socket");
			}
#	if defined(SO_PRIORITY)
			socklen_t optlen = sizeof(val);
			if (getsockopt(static_cast< int >(qusUdp->socketDescriptor()), SOL_SOCKET, SO_PRIORITY, &val, &optlen)
				== 0) {
				if (val == 0) {
					val = 6;
					setsockopt(static_cast< int >(qusUdp->socketDescriptor()), SOL_SOCKET, SO_PRIORITY, &val,
							   sizeof(val));
				}
			}
#	endif
#elif defined(Q_OS_WIN)
			if (hQoS) {
				struct sockaddr_in addr;
				memset(&addr, 0, sizeof(addr));
				addr.sin_family      = AF_INET;
				addr.sin_port        = htons(usPort);
				addr.sin_addr.s_addr = htonl(qhaRemote.toIPv4Address());

				dwFlowUDP = 0;
				if (!QOSAddSocketToFlow(hQoS, static_cast< SOCKET >(qusUdp->socketDescriptor()),
										reinterpret_cast< sockaddr * >(&addr),
										QOSTrafficTypeVoice, QOS_NON_ADAPTIVE_FLOW,
										reinterpret_cast< PQOS_FLOWID >(&dwFlowUDP)))
					qWarning("ServerHandler: Failed to add UDP to QOS");
			}
#endif
		}
	}

	emit connected();
}

void ServerHandler::setConnectionInfo(const QString &host, unsigned short port, const QString &username,
									  const QString &pw) {
	qsHostName = host;
	usPort     = port;
	qsUserName = username;
	qsPassword = pw;
}

void ServerHandler::getConnectionInfo(QString &host, unsigned short &port, QString &username, QString &pw) const {
	host     = qsHostName;
	port     = usPort;
	username = qsUserName;
	pw       = qsPassword;
}

bool ServerHandler::isStrong() const {
	return bStrong;
}

void ServerHandler::requestUserStats(unsigned int uiSession, bool statsOnly) {
	MumbleProto::UserStats mpus;
	mpus.set_session(uiSession);
	mpus.set_stats_only(statsOnly);
	sendMessage(mpus);
}

void ServerHandler::joinChannel(unsigned int uiSession, unsigned int channel) {
	static const QStringList EMPTY;

	joinChannel(uiSession, channel, EMPTY);
}

void ServerHandler::joinChannel(unsigned int uiSession, unsigned int channel,
								const QStringList &temporaryAccessTokens) {
	MumbleProto::UserState mpus;
	mpus.set_session(uiSession);
	mpus.set_channel_id(channel);

	for (const QString &tmpToken : temporaryAccessTokens) {
		mpus.add_temporary_access_tokens(tmpToken.toUtf8().constData());
	}

	sendMessage(mpus);
}

void ServerHandler::startListeningToChannel(unsigned int channel) {
	startListeningToChannels({ channel });
}

void ServerHandler::startListeningToChannels(const QList< unsigned int > &channelIDs) {
	if (channelIDs.isEmpty()) {
		return;
	}

	MumbleProto::UserState mpus;
	mpus.set_session(Global::get().uiSession);

	for (unsigned int currentChannel : channelIDs) {
		// The naming of the function is a bit unfortunate but what this does is to add
		// the channel ID to the message field listening_channel_add
		mpus.add_listening_channel_add(currentChannel);
	}

	sendMessage(mpus);
}

void ServerHandler::stopListeningToChannel(unsigned int channel) {
	stopListeningToChannels({ channel });
}

void ServerHandler::stopListeningToChannels(const QList< unsigned int > &channelIDs) {
	if (channelIDs.isEmpty()) {
		return;
	}

	MumbleProto::UserState mpus;
	mpus.set_session(Global::get().uiSession);

	for (unsigned int currentChannel : channelIDs) {
		// The naming of the function is a bit unfortunate but what this does is to add
		// the channel ID to the message field listening_channel_remove
		mpus.add_listening_channel_remove(currentChannel);
	}

	sendMessage(mpus);
}

void ServerHandler::createChannel(unsigned int parent_id, const QString &name, const QString &description,
								  unsigned int position, bool temporary, unsigned int maxUsers) {
	MumbleProto::ChannelState mpcs;
	mpcs.set_parent(parent_id);
	mpcs.set_name(u8(name));
	mpcs.set_description(u8(description));
	mpcs.set_position(static_cast< int >(position));
	mpcs.set_temporary(temporary);
	mpcs.set_max_users(maxUsers);
	sendMessage(mpcs);
}

void ServerHandler::requestBanList() {
	MumbleProto::BanList mpbl;
	mpbl.set_query(true);
	sendMessage(mpbl);
}

void ServerHandler::requestUserList() {
	MumbleProto::UserList mpul;
	sendMessage(mpul);
}

void ServerHandler::requestACL(unsigned int channel) {
	MumbleProto::ACL mpacl;
	mpacl.set_channel_id(channel);
	mpacl.set_query(true);
	sendMessage(mpacl);
}

void ServerHandler::registerUser(unsigned int uiSession) {
	MumbleProto::UserState mpus;
	mpus.set_session(uiSession);
	mpus.set_user_id(0);
	sendMessage(mpus);
}

void ServerHandler::kickUser(unsigned int uiSession, const QString &reason) {
	MumbleProto::UserRemove mpur;
	mpur.set_session(uiSession);
	mpur.set_reason(u8(reason));
	mpur.set_ban(false);
	sendMessage(mpur);
}

void ServerHandler::banUser(unsigned int uiSession, const QString &reason, bool banCertificate, bool banIP) {
	MumbleProto::UserRemove mpur;
	mpur.set_session(uiSession);
	mpur.set_reason(u8(reason));
	mpur.set_ban(true);
	mpur.set_ban_certificate(banCertificate);
	mpur.set_ban_ip(banIP);
	sendMessage(mpur);
}

void ServerHandler::sendUserTextMessage(unsigned int uiSession, const QString &message_) {
	MumbleProto::TextMessage mptm;
	mptm.add_session(uiSession);
	mptm.set_message(u8(message_));
	sendMessage(mptm);
}

void ServerHandler::sendChannelTextMessage(unsigned int channel, const QString &message_, bool tree) {
	MumbleProto::TextMessage mptm;
	if (tree) {
		mptm.add_tree_id(channel);
	} else {
		mptm.add_channel_id(channel);

		if (message_ == QString::fromUtf8(Global::get().ccHappyEaster + 10))
			Global::get().bHappyEaster = true;
	}
	mptm.set_message(u8(message_));
	sendMessage(mptm);
}

void ServerHandler::setUserComment(unsigned int uiSession, const QString &comment) {
	MumbleProto::UserState mpus;
	mpus.set_session(uiSession);
	mpus.set_comment(u8(comment));
	sendMessage(mpus);
}

void ServerHandler::setUserTexture(unsigned int uiSession, const QByteArray &qba) {
	QByteArray texture;

	if ((m_version >= Version::fromComponents(1, 2, 2)) || qba.isEmpty()) {
		texture = qba;
	} else {
		QByteArray raw = qba;

		QBuffer qb(&raw);
		qb.open(QIODevice::ReadOnly);

		QImageReader qir;
		qir.setDecideFormatFromContent(false);

		QByteArray fmt;
		if (!RichTextImage::isValidImage(qba, fmt)) {
			return;
		}

		qir.setFormat(fmt);
		qir.setDevice(&qb);

		QSize sz                 = qir.size();
		const int TEX_MAX_WIDTH  = 600;
		const int TEX_MAX_HEIGHT = 60;
		const int TEX_RGBA_SIZE  = TEX_MAX_WIDTH * TEX_MAX_HEIGHT * 4;
		sz.scale(TEX_MAX_WIDTH, TEX_MAX_HEIGHT, Qt::KeepAspectRatio);
		qir.setScaledSize(sz);

		QImage tex = qir.read();
		if (tex.isNull()) {
			return;
		}

		raw = QByteArray(TEX_RGBA_SIZE, 0);
		QImage img(reinterpret_cast< unsigned char * >(raw.data()), TEX_MAX_WIDTH, TEX_MAX_HEIGHT,
				   QImage::Format_ARGB32);

		QPainter imgp(&img);
		imgp.setRenderHint(QPainter::Antialiasing);
		imgp.setRenderHint(QPainter::TextAntialiasing);
		imgp.setCompositionMode(QPainter::CompositionMode_SourceOver);
		imgp.drawImage(0, 0, tex);

		texture = qCompress(QByteArray(reinterpret_cast< const char * >(img.bits()), TEX_RGBA_SIZE));
	}

	MumbleProto::UserState mpus;
	mpus.set_session(uiSession);
	mpus.set_texture(blob(texture));
	sendMessage(mpus);

	if (!texture.isEmpty()) {
		database->setBlob(sha1(texture), texture);
	}
}

void ServerHandler::setTokens(const QStringList &tokens) {
	MumbleProto::Authenticate msg;
	for (const QString &qs : tokens) {
		msg.add_tokens(u8(qs));
	}
	sendMessage(msg);
}

void ServerHandler::removeChannel(unsigned int channel) {
	MumbleProto::ChannelRemove mpcr;
	mpcr.set_channel_id(channel);
	sendMessage(mpcr);
}

void ServerHandler::addChannelLink(unsigned int channel, unsigned int link) {
	MumbleProto::ChannelState mpcs;
	mpcs.set_channel_id(channel);
	mpcs.add_links_add(link);
	sendMessage(mpcs);
}

void ServerHandler::removeChannelLink(unsigned int channel, unsigned int link) {
	MumbleProto::ChannelState mpcs;
	mpcs.set_channel_id(channel);
	mpcs.add_links_remove(link);
	sendMessage(mpcs);
}

void ServerHandler::requestChannelPermissions(unsigned int channel) {
	MumbleProto::PermissionQuery mppq;
	mppq.set_channel_id(channel);
	sendMessage(mppq);
}

void ServerHandler::setSelfMuteDeafState(bool mute, bool deaf) {
	MumbleProto::UserState mpus;
	mpus.set_self_mute(mute);
	mpus.set_self_deaf(deaf);
	sendMessage(mpus);
}

void ServerHandler::announceRecordingState(bool recording) {
	MumbleProto::UserState mpus;
	mpus.set_recording(recording);
	sendMessage(mpus);
}

QUrl ServerHandler::getServerURL(bool withPassword) const {
	QUrl url;

	url.setScheme(QLatin1String("mumble"));
	url.setHost(qsHostName);
	if (usPort != DEFAULT_MUMBLE_PORT) {
		url.setPort(usPort);
	}

	url.setUserName(qsUserName);

	if (withPassword && !qsPassword.isEmpty()) {
		url.setPassword(qsPassword);
	}

	return url;
}
