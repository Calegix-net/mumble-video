// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#include "Server.h"

#include "ACL.h"
#include "Channel.h"
#include "ClientType.h"
#include "Connection.h"
#include "DBState.h"
#include "EnvUtils.h"
#include "Group.h"
#include "HTMLFilter.h"
#include "HostAddress.h"
#include "LegacyPasswordHash.h"
#include "Meta.h"
#include "MumbleConstants.h"
#include "MumbleProtocol.h"
#include "PBKDF2.h"
#include "ProtoUtils.h"
#include "QtUtils.h"
#include "ServerUser.h"
#include "User.h"
#include "Version.h"
#include "VideoFragmentation.h"

#ifdef USE_ZEROCONF
#	include "Zeroconf.h"
#endif

#include "Utils.h"

#include "murmur/database/ACLCompat.h"
#include "murmur/database/DBUserData.h"
#include "murmur/database/UserProperty.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QRegularExpression>
#include <QtCore/QSet>
#include <QtCore/QXmlStreamAttributes>
#include <QtCore/QtEndian>
#include <QtNetwork/QHostInfo>
#include <QtNetwork/QSslConfiguration>

#include "TracyConstants.h"
#include <tracy/Tracy.hpp>
#include <tracy/TracyC.h>

#include <algorithm>
#include <cassert>
#include <chrono>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <vector>
#include <utility>

#ifdef Q_OS_WIN
#	include <qos2.h>
#	include <ws2tcpip.h>
#else
#	include <netinet/in.h>
#	include <poll.h>
#endif

ExecEvent::ExecEvent(std::function< void() > f) : QEvent(static_cast< QEvent::Type >(EXEC_QEVENT)) {
	func = f;
}

void ExecEvent::execute() {
	func();
}

SslServer::SslServer(QObject *p) : QTcpServer(p) {
}

void SslServer::incomingConnection(qintptr v) {
	QSslSocket *s = new QSslSocket(this);
	s->setSocketDescriptor(v);
	qlSockets.append(s);
}

QSslSocket *SslServer::nextPendingSSLConnection() {
	if (qlSockets.isEmpty())
		return nullptr;
	return qlSockets.takeFirst();
}


Server::Server(unsigned int snum, const ::mumble::db::ConnectionParameter &connectionParam, QObject *p)
	: QThread(p),
	  // Declared before m_dbWrapper, so it must be initialised before it too.
	  m_videoRouter(
		  [this](unsigned int subscriber, unsigned int sender) { return mayReceiveVideo(subscriber, sender); },
		  [this](unsigned int sender) { return mayShareVideo(sender); }),
	  m_dbWrapper(connectionParam) {
	tracy::SetThreadName("mumble-server");

	bValid     = true;
	iServerNum = snum;
#ifdef USE_ZEROCONF
	zeroconf = nullptr;
#endif
	bUsingMetaCert = false;

#ifdef Q_OS_UNIX
	aiNotify[0] = aiNotify[1] = -1;
#else
	hNotify = nullptr;
#endif
	qtTimeout = new QTimer(this);

	iCodecAlpha = iCodecBeta = 0;
	bPreferAlpha             = false;
	bOpus                    = true;

	qnamNetwork = nullptr;

	readParams();

	for (const QHostAddress &qha : qlBind) {
		SslServer *ss = new SslServer(this);

		connect(ss, SIGNAL(newConnection()), this, SLOT(newClient()), Qt::QueuedConnection);

		if (!ss->listen(qha, usPort)) {
			log(QString("Server: TCP Listen on %1 failed: %2").arg(addressToString(qha, usPort), ss->errorString()));
			bValid = false;
		} else {
			log(QString("Server listening on %1").arg(addressToString(qha, usPort)));
		}
		qlServer << ss;
	}

	if (!bValid)
		return;

	for (SslServer *ss : qlServer) {
		sockaddr_storage addr;
#ifdef Q_OS_UNIX
		int tcpsock   = static_cast< int >(ss->socketDescriptor());
		socklen_t len = sizeof(addr);
#else
		SOCKET tcpsock = ss->socketDescriptor();
		int len        = sizeof(addr);
#endif
		memset(&addr, 0, sizeof(addr));
		getsockname(tcpsock, reinterpret_cast< struct sockaddr * >(&addr), &len);
#ifdef Q_OS_UNIX
		int sock = ::socket(addr.ss_family, SOCK_DGRAM, 0);
#	ifdef Q_OS_LINUX
		int sockopt = 1;
		if (setsockopt(sock, IPPROTO_IP, IP_PKTINFO, &sockopt, sizeof(sockopt)))
			log(QString("Failed to set IP_PKTINFO for %1").arg(addressToString(ss->serverAddress(), usPort)));
		sockopt = 1;
		if (setsockopt(sock, IPPROTO_IPV6, IPV6_RECVPKTINFO, &sockopt, sizeof(sockopt)))
			log(QString("Failed to set IPV6_RECVPKTINFO for %1").arg(addressToString(ss->serverAddress(), usPort)));
#	endif
#else
#	ifndef SIO_UDP_CONNRESET
#		define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#	endif
		SOCKET sock           = ::WSASocket(addr.ss_family, SOCK_DGRAM, IPPROTO_UDP, nullptr, 0, WSA_FLAG_OVERLAPPED);
		DWORD dwBytesReturned = 0;
		BOOL bNewBehaviour    = FALSE;
		if (WSAIoctl(sock, SIO_UDP_CONNRESET, &bNewBehaviour, sizeof(bNewBehaviour), nullptr, 0, &dwBytesReturned,
					 nullptr, nullptr)
			== SOCKET_ERROR) {
			log(QString("Failed to set SIO_UDP_CONNRESET: %1").arg(WSAGetLastError()));
		}
#endif
		if (sock == INVALID_SOCKET) {
			log("Failed to create UDP Socket");
			bValid = false;
			return;
		} else {
			if (addr.ss_family == AF_INET6) {
				// Copy IPV6_V6ONLY attribute from tcp socket, it defaults to nonzero on Windows
				// See https://msdn.microsoft.com/en-us/library/windows/desktop/ms738574%28v=vs.85%29.aspx
				// This will fail for WindowsXP which is ok. Our TCP code will have split that up
				// into two sockets.
				int ipv6only     = 0;
				socklen_t optlen = sizeof(ipv6only);
				if (::getsockopt(tcpsock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast< char * >(&ipv6only), &optlen)
					== 0) {
					if (::setsockopt(sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast< const char * >(&ipv6only),
									 optlen)
						== SOCKET_ERROR) {
						log(QString("Failed to copy IPV6_V6ONLY socket attribute from tcp to udp socket"));
					}
				}
			}

			if (::bind(sock, reinterpret_cast< sockaddr * >(&addr), len) == SOCKET_ERROR) {
#ifdef Q_OS_WIN
				log(QString("Failed to bind UDP Socket to %1: %2")
						.arg(addressToString(ss->serverAddress(), usPort), WSAGetLastError()));
#else
				log(QString("Failed to bind UDP Socket to %1: %2")
						.arg(addressToString(ss->serverAddress(), usPort), errno));
#endif
			} else {
				// Sized for video, not voice: one screen-share frame is up to a hundred-odd JPEG tiles of
				// a dozen datagrams each, arriving from the sender in one burst and going back out to
				// every subscriber in one burst. Whatever overflows the platform default (a couple of
				// hundred kilobytes) is dropped silently, and on the viewer's screen each dropped tile is
				// a black rectangle until the next refresh. Best effort - the kernel may cap this.
				{
					const int bufferBytes = VIDEO_UDP_BUFFER_BYTES;
					if (setsockopt(sock, SOL_SOCKET, SO_RCVBUF, reinterpret_cast< const char * >(&bufferBytes),
								   sizeof(bufferBytes))
						|| setsockopt(sock, SOL_SOCKET, SO_SNDBUF, reinterpret_cast< const char * >(&bufferBytes),
									  sizeof(bufferBytes))) {
						log("Server: Failed to enlarge UDP socket buffers for video");
					}
					// setsockopt reports success even when the kernel clamps the value (Linux:
					// net.core.rmem_max / wmem_max, default 212992 -> an effective 416 KB), so the
					// branch above never fired on the one host where it mattered: a frame burst of
					// up to ~400 datagrams overflowed the buffer every time and 0.35% of video was
					// dropped at the socket with nothing in this log. Read the size back and say so.
					// Linux reports double the effective value (bookkeeping), so compare against the
					// request itself, not 2x.
					for (const auto &[opt, name] : { std::pair{ SO_RCVBUF, "receive" }, std::pair{ SO_SNDBUF, "send" } }) {
						int got       = 0;
						socklen_t len = sizeof(got);
						if (getsockopt(sock, SOL_SOCKET, opt, reinterpret_cast< char * >(&got), &len) == 0
							&& got < bufferBytes) {
							// The number reported, not the number read back. On Linux the kernel returns
							// twice the usable size - it counts its own per-skb bookkeeping - so printing
							// `got` told an admin on a stock host that their buffer was 425984 bytes when
							// what it actually holds is 212992. The comparison above is right either way,
							// because it is against the request rather than against 2x it.
#ifdef Q_OS_LINUX
							const int effective = got / 2;
#else
							const int effective = got;
#endif
							log(QString::fromLatin1("Server: UDP %1 buffer for video holds %2 bytes, wanted %3. "
													"Frame bursts will overflow it and tiles will be dropped; "
													"raise net.core.rmem_max/wmem_max to at least %3 on this host.")
									.arg(QLatin1String(name))
									.arg(effective)
									.arg(bufferBytes));
						}
					}
				}
#ifdef Q_OS_UNIX
				int val = 0xe0;
				if (setsockopt(sock, IPPROTO_IP, IP_TOS, &val, sizeof(val))) {
					val = 0x80;
					if (setsockopt(sock, IPPROTO_IP, IP_TOS, &val, sizeof(val)))
						log("Server: Failed to set TOS for UDP Socket");
				}
#	if defined(SO_PRIORITY)
				socklen_t optlen = sizeof(val);
				if (getsockopt(sock, SOL_SOCKET, SO_PRIORITY, &val, &optlen) == 0) {
					if (val == 0) {
						val = 6;
						setsockopt(sock, SOL_SOCKET, SO_PRIORITY, &val, sizeof(val));
					}
				}
#	endif
#endif
			}
			QSocketNotifier *qsn = new QSocketNotifier(sock, QSocketNotifier::Read, this);
			connect(qsn, SIGNAL(activated(int)), this, SLOT(udpActivated(int)));
			qlUdpSocket << sock;
			qlUdpNotifier << qsn;
		}
	}

	bValid = bValid && (qlServer.count() == qlBind.count()) && (qlUdpSocket.count() == qlBind.count());
	if (!bValid)
		return;

#ifdef Q_OS_UNIX
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, aiNotify) != 0) {
		log("Failed to create notify socket");
		bValid = false;
		return;
	}
#else
	hNotify = CreateEvent(nullptr, FALSE, FALSE, nullptr);
#endif

	connect(this, SIGNAL(tcpTransmit(QByteArray, unsigned int)), this, SLOT(tcpTransmitData(QByteArray, unsigned int)),
			Qt::QueuedConnection);
	connect(this, SIGNAL(reqSync(unsigned int)), this, SLOT(doSync(unsigned int)));

	for (unsigned int i = 1; i < iMaxUsers * 2; ++i)
		qqIds.enqueue(i);

	connect(qtTimeout, SIGNAL(timeout()), this, SLOT(checkTimeout()));
	connect(&m_handshakeTimeoutTimer, &QTimer::timeout, this, &Server::checkHandshakeTimeout);

	m_bans = m_dbWrapper.getBans(iServerNum);
	m_dbWrapper.initializeChannels(*this);
	m_dbWrapper.initializeChannelLinks(*this);

	initializeCert();

	if (qscCert.isNull() || qskKey.isNull()) {
		log("Unable to start server without certificate");
		bValid = false;
	}

	if (bValid) {
#ifdef USE_ZEROCONF
		if (bBonjour)
			initZeroconf();
#endif
		initRegister();
	}
}

void Server::startThread() {
	if (!isRunning()) {
		log("Starting voice thread");
		bRunning = true;

		for (QSocketNotifier *qsn : qlUdpNotifier) {
			qsn->setEnabled(false);
		}
		start(QThread::HighestPriority);
#ifdef Q_OS_LINUX
		// QThread::HighestPriority == Same as everything else...
		int policy;
		struct sched_param param;
		if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
			if (policy == SCHED_OTHER) {
				policy               = SCHED_FIFO;
				param.sched_priority = 1;
				pthread_setschedparam(pthread_self(), policy, &param);
			}
		}
#endif
	}
	if (!qtTimeout->isActive())
		qtTimeout->start(15500);
}

void Server::stopThread() {
	bRunning = false;
	if (isRunning()) {
		log("Ending voice thread");

#ifdef Q_OS_UNIX
		unsigned char val = 0;
		if (::write(aiNotify[1], &val, 1) != 1)
			log("Failed to signal voice thread");
#else
		SetEvent(hNotify);
#endif
		wait();

		for (QSocketNotifier *qsn : qlUdpNotifier) {
			qsn->setEnabled(true);
		}
	}
	qtTimeout->stop();
}

Server::~Server() {
#ifdef USE_ZEROCONF
	removeZeroconf();
#endif

	stopThread();

	for (QSocketNotifier *qsn : qlUdpNotifier) {
		delete qsn;
	}

#ifdef Q_OS_UNIX
	for (int s : qlUdpSocket)
		close(s);

	if (aiNotify[0] >= 0)
		close(aiNotify[0]);
	if (aiNotify[1] >= 0)
		close(aiNotify[1]);
#else
	for (SOCKET s : qlUdpSocket) {
		closesocket(s);
	}
	if (hNotify)
		CloseHandle(hNotify);
#endif
	clearACLCache();

	log("Stopped");
}

void Server::readParams() {
	qsPassword                         = Meta::mp->qsPassword;
	usPort                             = static_cast< unsigned short >(Meta::mp->usPort + iServerNum);
	iTimeout                           = Meta::mp->iTimeout;
	handshakeTimeout                   = Meta::mp->handshakeTimeout;
	iMaxBandwidth                      = Meta::mp->iMaxBandwidth;
	iMaxUsers                          = Meta::mp->iMaxUsers;
	iMaxUsersPerChannel                = Meta::mp->iMaxUsersPerChannel;
	iMaxTextMessageLength              = Meta::mp->iMaxTextMessageLength;
	iMaxImageMessageLength             = Meta::mp->iMaxImageMessageLength;
	bAllowHTML                         = Meta::mp->bAllowHTML;
	iDefaultChan                       = Meta::mp->iDefaultChan;
	bRememberChan                      = Meta::mp->bRememberChan;
	iRememberChanDuration              = Meta::mp->iRememberChanDuration;
	qsWelcomeText                      = Meta::mp->qsWelcomeText;
	qsWelcomeTextFile                  = Meta::mp->qsWelcomeTextFile;
	qlBind                             = Meta::mp->qlBind;
	qsRegName                          = Meta::mp->qsRegName;
	qsRegPassword                      = Meta::mp->qsRegPassword;
	qsRegHost                          = Meta::mp->qsRegHost;
	qsRegLocation                      = Meta::mp->qsRegLocation;
	qurlRegWeb                         = Meta::mp->qurlRegWeb;
	bBonjour                           = Meta::mp->bBonjour;
	bAllowPing                         = Meta::mp->bAllowPing;
	allowRecording                     = Meta::mp->allowRecording;
	rollingStatsWindow                 = Meta::mp->rollingStatsWindow;
	bCertRequired                      = Meta::mp->bCertRequired;
	bForceExternalAuth                 = Meta::mp->bForceExternalAuth;
	qrUserName                         = QRegularExpression(Meta::mp->userNamePattern);
	qrChannelName                      = QRegularExpression(Meta::mp->channelNamePattern);
	iMessageLimit                      = Meta::mp->iMessageLimit;
	iMessageBurst                      = Meta::mp->iMessageBurst;
	iPluginMessageLimit                = Meta::mp->iPluginMessageLimit;
	iPluginMessageBurst                = Meta::mp->iPluginMessageBurst;
	iVideoMessageLimit                 = Meta::mp->iVideoMessageLimit;
	iVideoMessageBurst                 = Meta::mp->iVideoMessageBurst;
	iVideoBandwidth                    = Meta::mp->iVideoBandwidth;
	iVideoStreamsPerChannel            = Meta::mp->iVideoStreamsPerChannel;
	iVideoRekeySequence                = Meta::mp->iVideoRekeySequence;
	broadcastListenerVolumeAdjustments = Meta::mp->broadcastListenerVolumeAdjustments;
	m_suggestVersion                   = Meta::mp->m_suggestVersion;
	m_suggestPositional                = Meta::mp->suggestPositional;
	m_suggestPushToTalk                = Meta::mp->suggestPushToTalk;
	iOpusThreshold                     = Meta::mp->iOpusThreshold;
	iChannelNestingLimit               = Meta::mp->iChannelNestingLimit;
	iChannelCountLimit                 = Meta::mp->iChannelCountLimit;

	QString qsHost;
	m_dbWrapper.getConfigurationTo(iServerNum, "host", qsHost);

	if (!qsHost.isEmpty()) {
		qlBind.clear();
		for (const QString &host : qsHost.split(QRegularExpression(QLatin1String("\\s+")), Qt::SkipEmptyParts)) {
			QHostAddress qhaddr;
			if (qhaddr.setAddress(qsHost)) {
				qlBind << qhaddr;
			} else {
				bool found   = false;
				QHostInfo hi = QHostInfo::fromName(host);
				for (QHostAddress qha : hi.addresses()) {
					if ((qha.protocol() == QAbstractSocket::IPv4Protocol)
						|| (qha.protocol() == QAbstractSocket::IPv6Protocol)) {
						qlBind << qha;
						found = true;
					}
				}
				if (!found) {
					log(QString("Lookup of bind hostname %1 failed").arg(host));
				}
			}
		}
		for (const QHostAddress &qha : qlBind) {
			log(QString("Binding to address %1").arg(qha.toString()));
		}
		if (qlBind.isEmpty())
			qlBind = Meta::mp->qlBind;
	}

	m_dbWrapper.getConfigurationTo(iServerNum, "password", qsPassword);
	m_dbWrapper.getConfigurationTo(iServerNum, "port", usPort);
	m_dbWrapper.getConfigurationTo(iServerNum, "timeout", iTimeout);
	m_dbWrapper.getConfigurationTo(iServerNum, "bandwidth", iMaxBandwidth);
	m_dbWrapper.getConfigurationTo(iServerNum, "users", iMaxUsers);
	m_dbWrapper.getConfigurationTo(iServerNum, "usersperchannel", iMaxUsersPerChannel);
	m_dbWrapper.getConfigurationTo(iServerNum, "textmessagelength", iMaxTextMessageLength);
	m_dbWrapper.getConfigurationTo(iServerNum, "imagemessagelength", iMaxImageMessageLength);
	m_dbWrapper.getConfigurationTo(iServerNum, "allowhtml", bAllowHTML);
	m_dbWrapper.getConfigurationTo(iServerNum, "defaultchannel", iDefaultChan);
	m_dbWrapper.getConfigurationTo(iServerNum, "rememberchannel", bRememberChan);
	m_dbWrapper.getConfigurationTo(iServerNum, "rememberchannelduration", iRememberChanDuration);
	m_dbWrapper.getConfigurationTo(iServerNum, "welcometext", qsWelcomeText);
	m_dbWrapper.getConfigurationTo(iServerNum, "welcometextfile", qsWelcomeTextFile);

	if (!qsWelcomeTextFile.isEmpty()) {
		if (qsWelcomeText.isEmpty()) {
			QFile f(qsWelcomeTextFile);
			if (f.open(QFile::ReadOnly | QFile::Text)) {
				QTextStream in(&f);
				qsWelcomeText = in.readAll();
				f.close();
			} else {
				log(QString("Failed to open welcome text file %1").arg(qsWelcomeTextFile));
			}
		} else {
			log(QString("Ignoring welcometextfile %1 because welcometext is defined").arg(qsWelcomeTextFile));
		}
	}

	m_dbWrapper.getConfigurationTo(iServerNum, "registername", qsRegName);
	m_dbWrapper.getConfigurationTo(iServerNum, "registerpassword", qsRegPassword);
	m_dbWrapper.getConfigurationTo(iServerNum, "registerhostname", qsRegHost);
	m_dbWrapper.getConfigurationTo(iServerNum, "registerlocation", qsRegLocation);

	QString registerURL = qurlRegWeb.toString();
	m_dbWrapper.getConfigurationTo(iServerNum, "registerurl", registerURL);
	qurlRegWeb = QUrl(std::move(registerURL));

	m_dbWrapper.getConfigurationTo(iServerNum, "bonjour", bBonjour);
	m_dbWrapper.getConfigurationTo(iServerNum, "allowping", bAllowPing);
	m_dbWrapper.getConfigurationTo(iServerNum, "certrequired", bCertRequired);
	m_dbWrapper.getConfigurationTo(iServerNum, "forceExternalAuth", bForceExternalAuth);

	QString suggestVersion = Version::toConfigString(m_suggestVersion);
	m_dbWrapper.getConfigurationTo(iServerNum, "suggestversion", suggestVersion);
	m_suggestVersion = Version::fromString(suggestVersion);


	m_dbWrapper.getConfigurationTo(iServerNum, "suggestpositional", m_suggestPositional);
	m_dbWrapper.getConfigurationTo(iServerNum, "suggestpushtotalk", m_suggestPushToTalk);
	m_dbWrapper.getConfigurationTo(iServerNum, "rollingStatsWindow", rollingStatsWindow);

	m_dbWrapper.getConfigurationTo(iServerNum, "opusthreshold", iOpusThreshold);

	m_dbWrapper.getConfigurationTo(iServerNum, "channelnestinglimit", iChannelNestingLimit);
	m_dbWrapper.getConfigurationTo(iServerNum, "channelcountlimit", iChannelCountLimit);

	QString regex = qrUserName.pattern();
	m_dbWrapper.getConfigurationTo(iServerNum, "username", regex);
	qrUserName = QRegularExpression(QRegularExpression::anchoredPattern(std::move(regex)));
	regex      = qrChannelName.pattern();
	m_dbWrapper.getConfigurationTo(iServerNum, "channelname", regex);
	qrChannelName = QRegularExpression(QRegularExpression::anchoredPattern(std::move(regex)));

	m_dbWrapper.getConfigurationTo(iServerNum, "messagelimit", iMessageLimit);
	if (iMessageLimit < 1) { // Prevent disabling messages entirely
		iMessageLimit = 1;
	}
	m_dbWrapper.getConfigurationTo(iServerNum, "messageburst", iMessageBurst);
	if (iMessageBurst < 1) { // Prevent disabling messages entirely
		iMessageBurst = 1;
	}

	m_dbWrapper.getConfigurationTo(iServerNum, "pluginmessagelimit", iPluginMessageLimit);
	if (iPluginMessageLimit < 1) { // Prevent disabling messages entirely
		iPluginMessageLimit = 1;
	}
	m_dbWrapper.getConfigurationTo(iServerNum, "pluginmessageburst", iPluginMessageBurst);
	if (iPluginMessageBurst < 1) { // Prevent disabling messages entirely
		iPluginMessageBurst = 1;
	}
	m_dbWrapper.getConfigurationTo(iServerNum, "videomessagelimit", iVideoMessageLimit);
	if (iVideoMessageLimit < 1) { // Prevent disabling video control entirely
		iVideoMessageLimit = 1;
	}
	m_dbWrapper.getConfigurationTo(iServerNum, "videomessageburst", iVideoMessageBurst);
	if (iVideoMessageBurst < 1) { // Prevent disabling video control entirely
		iVideoMessageBurst = 1;
	}
	m_dbWrapper.getConfigurationTo(iServerNum, "videobandwidth", iVideoBandwidth);
	m_dbWrapper.getConfigurationTo(iServerNum, "videostreamsperchannel", iVideoStreamsPerChannel);
	m_dbWrapper.getConfigurationTo(iServerNum, "broadcastlistenervolumeadjustments",
								   broadcastListenerVolumeAdjustments);
}

void Server::setLiveConf(const QString &key, const QString &value) {
	QString v = value.trimmed().isEmpty() ? QString() : value;
	int i     = v.toInt();
	if ((key == "password") || (key == "serverpassword"))
		qsPassword = !v.isNull() ? v : Meta::mp->qsPassword;
	else if (key == "timeout")
		iTimeout = i ? i : Meta::mp->iTimeout;
	else if (key == "bandwidth") {
		int length = i ? i : Meta::mp->iMaxBandwidth;
		if (length != iMaxBandwidth) {
			iMaxBandwidth = length;
			MumbleProto::ServerConfig mpsc;
			mpsc.set_max_bandwidth(static_cast< unsigned int >(length));
			sendAll(mpsc);
		}
	} else if (key == "videobandwidth" || key == "videostreamsperchannel") {
		// 0 is a real value here, "no limit", so only an empty value falls back to the default.
		const bool bandwidth  = key == "videobandwidth";
		unsigned int &setting = bandwidth ? iVideoBandwidth : iVideoStreamsPerChannel;
		const unsigned int value =
			v.isNull() ? (bandwidth ? Meta::mp->iVideoBandwidth : Meta::mp->iVideoStreamsPerChannel) : v.toUInt();
		if (value != setting) {
			setting = value;
			MumbleProto::ServerConfig mpsc;
			if (bandwidth) {
				mpsc.set_max_video_bandwidth(value);
			} else {
				mpsc.set_max_video_streams_per_channel(value);
			}
			sendAll(mpsc);
		}
	} else if (key == "users") {
		unsigned int newmax = i ? static_cast< unsigned int >(i) : Meta::mp->iMaxUsers;
		if (iMaxUsers == newmax)
			return;

		iMaxUsers = newmax;
		qqIds.clear();
		for (unsigned int id = 1; id < iMaxUsers * 2; ++id)
			if (!qhUsers.contains(id))
				qqIds.enqueue(id);

		MumbleProto::ServerConfig mpsc;
		mpsc.set_max_users(iMaxUsers);
		sendAll(mpsc);
	} else if (key == "usersperchannel")
		iMaxUsersPerChannel = i ? static_cast< unsigned int >(i) : Meta::mp->iMaxUsersPerChannel;
	else if (key == "textmessagelength") {
		int length = i ? i : Meta::mp->iMaxTextMessageLength;
		if (length != iMaxTextMessageLength) {
			iMaxTextMessageLength = length;
			MumbleProto::ServerConfig mpsc;
			mpsc.set_message_length(static_cast< unsigned int >(length));
			sendAll(mpsc);
		}
	} else if (key == "imagemessagelength") {
		int length = i ? i : Meta::mp->iMaxImageMessageLength;
		if (length != iMaxImageMessageLength) {
			iMaxImageMessageLength = length;
			MumbleProto::ServerConfig mpsc;
			mpsc.set_image_message_length(static_cast< unsigned int >(length));
			sendAll(mpsc);
		}
	} else if (key == "allowhtml") {
		bool allow = !v.isNull() ? QVariant(v).toBool() : Meta::mp->bAllowHTML;
		if (allow != bAllowHTML) {
			bAllowHTML = allow;
			MumbleProto::ServerConfig mpsc;
			mpsc.set_allow_html(bAllowHTML);
			sendAll(mpsc);
		}
	} else if (key == "defaultchannel")
		iDefaultChan = i ? static_cast< unsigned int >(i) : Meta::mp->iDefaultChan;
	else if (key == "rememberchannel")
		bRememberChan = !v.isNull() ? QVariant(v).toBool() : Meta::mp->bRememberChan;
	else if (key == "rememberchannelduration") {
		iRememberChanDuration = !v.isNull() ? v.toInt() : Meta::mp->iRememberChanDuration;
		if (iRememberChanDuration < 0) {
			iRememberChanDuration = 0;
		}
	} else if (key == "welcometext") {
		QString text = !v.isNull() ? v : Meta::mp->qsWelcomeText;
		if (text != qsWelcomeText) {
			qsWelcomeText = text;
		}
	} else if (key == "registername") {
		QString text = !v.isNull() ? v : Meta::mp->qsRegName;
		if (text != qsRegName) {
			qsRegName = text;
			if (!qsRegName.isEmpty()) {
				MumbleProto::ChannelState mpcs;
				mpcs.set_channel_id(0);
				mpcs.set_name(u8(qsRegName));
				sendAll(mpcs);
			}
		}
	} else if (key == "registerpassword")
		qsRegPassword = !v.isNull() ? v : Meta::mp->qsRegPassword;
	else if (key == "registerhostname")
		qsRegHost = !v.isNull() ? v : Meta::mp->qsRegHost;
	else if (key == "registerlocation")
		qsRegLocation = !v.isNull() ? v : Meta::mp->qsRegLocation;
	else if (key == "registerurl")
		qurlRegWeb = !v.isNull() ? v : Meta::mp->qurlRegWeb;
	else if (key == "certrequired")
		bCertRequired = !v.isNull() ? QVariant(v).toBool() : Meta::mp->bCertRequired;
	else if (key == "forceExternalAuth")
		bForceExternalAuth = !v.isNull() ? QVariant(v).toBool() : Meta::mp->bForceExternalAuth;
	else if (key == "bonjour") {
		bBonjour = !v.isNull() ? QVariant(v).toBool() : Meta::mp->bBonjour;
#ifdef USE_ZEROCONF
		if (bBonjour && !zeroconf) {
			initZeroconf();
		} else if (!bBonjour && zeroconf) {
			removeZeroconf();
		}
#endif
	} else if (key == "allowping")
		bAllowPing = !v.isNull() ? QVariant(v).toBool() : Meta::mp->bAllowPing;
	else if (key == "allowrecording")
		allowRecording = !v.isNull() ? QVariant(v).toBool() : Meta::mp->allowRecording;
	else if (key == "rollingStatsWindow")
		rollingStatsWindow = i ? static_cast< unsigned int >(i) : Meta::mp->rollingStatsWindow;
	else if (key == "username")
		qrUserName =
			QRegularExpression(QRegularExpression::anchoredPattern(!v.isNull() ? v : Meta::mp->userNamePattern));
	else if (key == "channelname")
		qrChannelName =
			QRegularExpression(QRegularExpression::anchoredPattern(!v.isNull() ? v : Meta::mp->channelNamePattern));
	else if (key == "suggestversion")
		m_suggestVersion = !v.isNull() ? Version::fromConfig(v) : Meta::mp->m_suggestVersion;
	else if (key == "suggestpositional")
		m_suggestPositional =
			!v.isNull() ? (v.isEmpty() ? std::nullopt : std::optional< bool >(v.compare("true", Qt::CaseInsensitive)))
						: Meta::mp->suggestPositional;
	else if (key == "suggestpushtotalk")
		m_suggestPushToTalk =
			!v.isNull() ? (v.isEmpty() ? std::nullopt : std::optional< bool >(v.compare("true", Qt::CaseInsensitive)))
						: Meta::mp->suggestPushToTalk;
	else if (key == "opusthreshold")
		iOpusThreshold = (i >= 0 && !v.isNull()) ? qBound(0, i, 100) : Meta::mp->iOpusThreshold;
	else if (key == "channelnestinglimit")
		iChannelNestingLimit = (i >= 0 && !v.isNull()) ? i : Meta::mp->iChannelNestingLimit;
	else if (key == "channelcountlimit")
		iChannelCountLimit = (i >= 0 && !v.isNull()) ? i : Meta::mp->iChannelCountLimit;
	else if (key == "messagelimit") {
		iMessageLimit = (!v.isNull()) ? v.toUInt() : Meta::mp->iMessageLimit;
		if (iMessageLimit < 1) {
			iMessageLimit = 1;
		}
	} else if (key == "messageburst") {
		iMessageBurst = (!v.isNull()) ? v.toUInt() : Meta::mp->iMessageBurst;
		if (iMessageBurst < 1) {
			iMessageBurst = 1;
		}
	} else if (key == "broadcastlistenervolumeadjustments") {
		broadcastListenerVolumeAdjustments =
			(!v.isNull() ? QVariant(v).toBool() : Meta::mp->broadcastListenerVolumeAdjustments);
	}
}

#ifdef USE_ZEROCONF
void Server::initZeroconf() {
	zeroconf = new Zeroconf();
	if (zeroconf->isOk()) {
		log("Registering zeroconf service...");
		zeroconf->registerService(BonjourRecord(qsRegName, "_mumble._tcp", ""), usPort);
		return;
	}

	delete zeroconf;
	zeroconf = nullptr;
}

void Server::removeZeroconf() {
	if (!zeroconf) {
		return;
	}

	if (zeroconf->isOk()) {
		log("Unregistering zeroconf service...");
	}

	delete zeroconf;
	zeroconf = nullptr;
}
#endif

std::span< const Mumble::Protocol::byte >
	Server::handlePing(const Mumble::Protocol::UDPDecoder< Mumble::Protocol::Role::Server > &decoder,
					   Mumble::Protocol::UDPPingEncoder< Mumble::Protocol::Role::Server > &encoder,
					   bool expectExtended) {
	Mumble::Protocol::PingData pingData = decoder.getPingData();

	if (pingData.requestAdditionalInformation) {
		pingData.requestAdditionalInformation = false;

		pingData.serverVersion = Version::get();
		assert(qhUsers.size() >= static_cast< int >(m_botCount));
		pingData.userCount                     = static_cast< unsigned int >(qhUsers.size()) - m_botCount;
		pingData.maxUserCount                  = iMaxUsers;
		pingData.maxBandwidthPerUser           = static_cast< unsigned int >(iMaxBandwidth);
		pingData.containsAdditionalInformation = true;
	} else if (expectExtended) {
		// Return zero-length span
		return {};
	}

	// Encode in the same protocol version that we decoded with
	encoder.setProtocolVersion(decoder.getProtocolVersion());

	return encoder.encodePingPacket(pingData);
}


void Server::customEvent(QEvent *evt) {
	if (evt->type() == EXEC_QEVENT)
		static_cast< ExecEvent * >(evt)->execute();
}

void Server::udpActivated(int socket) {
	// At this part we are only expecting pings of clients we don't know yet -> thus we also don't know which protocol
	// version they are using.
	m_udpDecoder.setProtocolVersion(Version::UNKNOWN);

	qint32 len;

	sockaddr_storage from;
#ifdef Q_OS_UNIX
#	ifdef Q_OS_LINUX
	struct msghdr msg;
	struct iovec iov[1];

	iov[0].iov_base = m_udpDecoder.getBuffer().data();
	iov[0].iov_len  = m_udpDecoder.getBuffer().size();

	uint8_t controldata[CMSG_SPACE(std::max(sizeof(struct in6_pktinfo), sizeof(struct in_pktinfo)))];

	memset(&msg, 0, sizeof(msg));
	msg.msg_name       = reinterpret_cast< struct sockaddr * >(&from);
	msg.msg_namelen    = sizeof(from);
	msg.msg_iov        = iov;
	msg.msg_iovlen     = 1;
	msg.msg_control    = controldata;
	msg.msg_controllen = sizeof(controldata);

	int &sock = socket;
	len       = static_cast< qint32 >(::recvmsg(sock, &msg, 0));
#	else
	socklen_t fromlen = sizeof(from);
	int &sock         = socket;
	len = static_cast< qint32 >(::recvfrom(sock, m_udpDecoder.getBuffer().data(), m_udpDecoder.getBuffer().size(), 0,
										   reinterpret_cast< struct sockaddr * >(&from), &fromlen));
#	endif
#else
	int fromlen = static_cast< int >(sizeof(from));
	SOCKET sock = static_cast< SOCKET >(socket);
	len         = ::recvfrom(sock, reinterpret_cast< char * >(m_udpDecoder.getBuffer().data()),
							 static_cast< int >(m_udpDecoder.getBuffer().size()), 0,
							 reinterpret_cast< struct sockaddr * >(&from), &fromlen);
#endif

	if (len < 0) {
		// Socket error
		return;
	}

	std::span< Mumble::Protocol::byte > inputData(&m_udpDecoder.getBuffer()[0], static_cast< std::size_t >(len));

	if (bAllowPing && m_udpDecoder.decodePing(inputData)
		&& m_udpDecoder.getMessageType() == Mumble::Protocol::UDPMessageType::Ping) {
		std::span< const Mumble::Protocol::byte > encodedPing = handlePing(m_udpDecoder, m_udpPingEncoder, true);

		if (!encodedPing.empty()) {
#ifdef Q_OS_LINUX
			// There will be space for only one header, and the only data we have asked for is the incoming
			// address. So we can reuse most of the same msg and control data.
			iov[0].iov_len  = encodedPing.size();
			iov[0].iov_base = const_cast< Mumble::Protocol::byte * >(encodedPing.data());
			::sendmsg(sock, &msg, 0);
#else
#	ifdef Q_OS_WIN
			using size_type = int;
#	else
			using size_type = std::size_t;
#	endif
			::sendto(sock, reinterpret_cast< const char * >(encodedPing.data()),
					 static_cast< size_type >(encodedPing.size()), 0, reinterpret_cast< struct sockaddr * >(&from),
					 fromlen);
#endif
		}
	}
}

void Server::run() {
	tracy::SetThreadName("Audio");

	qint32 len;
	// Sized for the larger of the two media channels: audio and video share this socket and are only
	// told apart after the datagram has been read, so a video datagram must not be truncated on the way
	// in just because audio's limit is smaller.
#if defined(__LP64__)
	unsigned char encbuff[Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE + 8];
	unsigned char *encrypt = encbuff + 4;
#else
	unsigned char encrypt[Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE];
#endif
	unsigned char buffer[Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE];

	sockaddr_storage from;
	unsigned int nfds = static_cast< unsigned int >(qlUdpSocket.count());

#ifdef Q_OS_UNIX
	socklen_t fromlen;
	std::vector< struct pollfd > fds;
	fds.resize(static_cast< std::size_t >(nfds + 1));

	for (unsigned int i = 0; i < nfds; ++i) {
		fds[i].fd      = qlUdpSocket.at(static_cast< int >(i));
		fds[i].events  = POLLIN;
		fds[i].revents = 0;
	}

	fds[nfds].fd      = aiNotify[0];
	fds[nfds].events  = POLLIN;
	fds[nfds].revents = 0;
#else
	int fromlen;
	std::vector< SOCKET > fds;
	fds.resize(nfds);
	std::vector< HANDLE > events;
	events.resize(nfds + 1);
	for (unsigned int i = 0; i < nfds; ++i) {
		fds[i]    = qlUdpSocket.at(i);
		events[i] = CreateEvent(nullptr, FALSE, FALSE, nullptr);
		::WSAEventSelect(fds[i], events[i], FD_READ);
	}
	events[nfds] = hNotify;
#endif

	++nfds;

	while (bRunning) {
		FrameMarkNamed(TracyConstants::UDP_FRAME);

#ifdef Q_OS_UNIX
		int pret = poll(fds.data(), nfds, -1);
		if (pret <= 0) {
			if (errno == EINTR)
				continue;
			qCritical("poll failure");
			bRunning = false;
			break;
		}

		if (fds[nfds - 1].revents) {
			// Drain pipe
			unsigned char val;
			while (::recv(aiNotify[0], &val, 1, MSG_DONTWAIT) == 1) {
			};
			break;
		}

		for (unsigned int i = 0; i < nfds - 1; ++i) {
			if (fds[i].revents) {
				if (fds[i].revents & (POLLHUP | POLLERR | POLLNVAL)) {
					qCritical("poll event failure");
					bRunning = false;
					break;
				}

				int sock = fds[i].fd;
#else
		for (unsigned int i = 0; i < 1; ++i) {
			{
				DWORD ret = WaitForMultipleObjects(nfds, events.data(), FALSE, INFINITE);
				if (ret == (WAIT_OBJECT_0 + nfds - 1)) {
					break;
				}
				if (ret == WAIT_FAILED) {
					qCritical("UDP wait failed");
					bRunning = false;
					break;
				}
				SOCKET sock = fds[ret - WAIT_OBJECT_0];
#endif

				fromlen = sizeof(from);
#ifdef Q_OS_WIN
				len = ::recvfrom(sock, reinterpret_cast< char * >(encrypt), Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE,
								 0, reinterpret_cast< struct sockaddr * >(&from), &fromlen);
#else
#	ifdef Q_OS_LINUX
				struct msghdr msg;
				struct iovec iov[1];

				iov[0].iov_base = encrypt;
				iov[0].iov_len  = Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE;

				uint8_t controldata[CMSG_SPACE(std::max(sizeof(struct in6_pktinfo), sizeof(struct in_pktinfo)))];

				memset(&msg, 0, sizeof(msg));
				msg.msg_name       = reinterpret_cast< struct sockaddr * >(&from);
				msg.msg_namelen    = sizeof(from);
				msg.msg_iov        = iov;
				msg.msg_iovlen     = 1;
				msg.msg_control    = controldata;
				msg.msg_controllen = sizeof(controldata);

				len = static_cast< qint32 >(::recvmsg(sock, &msg, 0));
				Q_UNUSED(fromlen);
#	else
				len = static_cast< qint32 >(::recvfrom(sock, encrypt, Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE, 0,
													   reinterpret_cast< struct sockaddr * >(&from), &fromlen));
#	endif
#endif

				// Capture only the processing without the polling
				ZoneScopedN(TracyConstants::UDP_PACKET_PROCESSING_ZONE);

				if (len == 0) {
					break;
				} else if (len == SOCKET_ERROR) {
					break;
				} else if (len < 5) {
					// 4 bytes crypt header + type + session
					continue;
				} else if (static_cast< unsigned int >(len) > Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE) {
					// This will also catch the len == -1 case (indicating error)
					static_assert(static_cast< unsigned int >(-1) > Mumble::Protocol::MAX_MEDIA_DATAGRAM_SIZE,
								  "Invalid assumption");
					continue;
				}

				QReadLocker rl(&qrwlVoiceThread);

				quint16 port = (from.ss_family == AF_INET6) ? (reinterpret_cast< sockaddr_in6 * >(&from)->sin6_port)
															: (reinterpret_cast< sockaddr_in * >(&from)->sin_port);
				const HostAddress &ha = HostAddress(from);

				const QPair< HostAddress, quint16 > &key = QPair< HostAddress, quint16 >(ha, port);

				ServerUser *u = qhPeerUsers.value(key);

				if (u) {
					m_udpDecoder.setProtocolVersion(u->m_version);
				} else {
					m_udpDecoder.setProtocolVersion(Version::UNKNOWN);
				}
				// This may be a general ping requesting server details, unencrypted.
				if (bAllowPing
					&& m_udpDecoder.decodePing(
						std::span< Mumble::Protocol::byte >(encrypt, static_cast< std::size_t >(len)))
					&& m_udpDecoder.getMessageType() == Mumble::Protocol::UDPMessageType::Ping) {
					ZoneScopedN(TracyConstants::PING_PROCESSING_ZONE);

					std::span< const Mumble::Protocol::byte > encodedPing =
						handlePing(m_udpDecoder, m_udpPingEncoder, true);

					if (!encodedPing.empty()) {
#ifdef Q_OS_LINUX
						// We are only reading from the buffer and thus the const_cast should be fine
						iov[0].iov_base = const_cast< Mumble::Protocol::byte * >(encodedPing.data());
						iov[0].iov_len  = encodedPing.size();
						::sendmsg(sock, &msg, 0);
#else
#	ifdef Q_OS_WIN
						using size_type = int;
#	else
						using size_type = std::size_t;
#	endif
						::sendto(sock, reinterpret_cast< const char * >(encodedPing.data()),
								 static_cast< size_type >(encodedPing.size()), 0,
								 reinterpret_cast< struct sockaddr * >(&from), fromlen);
#endif
					}

					continue;
				}


				// Everything from here on is an encrypted media datagram. From a user who speaks video it
				// carries a channel byte in the clear: audio and video hold separate crypt states with
				// separate sequence spaces, so the receiver has to know which one to use before it can
				// decrypt anything. From anyone else - a stock Mumble client - it is the plain audio
				// datagram it always was. Which of the two it is comes from what the user advertised (see
				// ServerUser::m_videoCapable), never from the bytes, which cannot tell them apart.
				const unsigned char *audio = encrypt;

				if (u && u->m_videoCapable) {
					if (static_cast< Mumble::Protocol::byte >(encrypt[0]) == Mumble::Protocol::MEDIA_CHANNEL_VIDEO) {
						relayVideo(u, reinterpret_cast< const Mumble::Protocol::byte * >(encrypt),
								   static_cast< std::size_t >(len));

						continue;
					}

					if (static_cast< Mumble::Protocol::byte >(encrypt[0]) != Mumble::Protocol::MEDIA_CHANNEL_AUDIO) {
						continue;
					}

					// Past the channel byte is exactly what the audio crypt state used to receive.
					audio = encrypt + 1;
					len -= 1;
				}

				if (u) {
					if (!checkDecrypt(u, audio, buffer, static_cast< unsigned int >(len))) {
						continue;
					}
				} else {
					ZoneScopedN(TracyConstants::DECRYPT_UNKNOWN_PEER_ZONE);

					// Unknown peer. Each candidate is tried under its own framing. Video is never
					// accepted from a peer not yet identified this way: trial decryption against every
					// user on the host is not worth doing for it, as it is high rate and a client always
					// sends audio or a ping first.
					for (ServerUser *usr : qhHostUsers.value(ha)) {
						const qint32 channelBytes = usr->m_videoCapable ? 1 : 0;

						if (channelBytes > 0
							&& static_cast< Mumble::Protocol::byte >(encrypt[0])
								   != Mumble::Protocol::MEDIA_CHANNEL_AUDIO) {
							continue;
						}

						if (checkDecrypt(usr, encrypt + channelBytes, buffer,
										 static_cast< unsigned int >(
											 len - channelBytes))) { // checkDecrypt takes the User's qrwlCrypt lock.
							len -= channelBytes;
							// Every time we relock, reverify users' existence.
							// The main thread might delete the user while the lock isn't held.
							unsigned int uiSession = usr->uiSession;
							rl.unlock();
							qrwlVoiceThread.lockForWrite();
							if (qhUsers.contains(uiSession)) {
								u             = usr;
								u->sUdpSocket = sock;
								memcpy(&u->saiUdpAddress, &from, sizeof(from));
								removeHostUser(u);
								qhPeerUsers.insert(key, u);
							}
							qrwlVoiceThread.unlock();
							rl.relock();
							if (u && !qhUsers.contains(uiSession))
								u = nullptr;
							break;
						}
					}
					if (!u) {
						continue;
					}
				}
				len -= 4;

				// Nothing that is not video is ever longer than this: it is what every encoder produces, and all
				// the TCP tunnel accepts. The socket reads more only because video needs it, so past this point
				// the extra length can only be a client sending what no client makes.
				if (static_cast< std::size_t >(len) > Mumble::Protocol::MAX_UDP_PACKET_SIZE) {
					continue;
				}

				if (m_udpDecoder.decode(std::span< Mumble::Protocol::byte >(buffer, static_cast< std::size_t >(len)))) {
					switch (m_udpDecoder.getMessageType()) {
						case Mumble::Protocol::UDPMessageType::Audio: {
							Mumble::Protocol::AudioData audioData = m_udpDecoder.getAudioData();

							// Allow all voice packets through by default.
							bool ok = true;
							// ...Unless we're in Opus mode. In Opus mode, only Opus packets are allowed.
							if (bOpus && audioData.usedCodec != Mumble::Protocol::AudioCodec::Opus) {
								ok = false;
							}

							if (ok) {
								u->aiUdpFlag = 1;

								// Add session id
								audioData.senderSession = u->uiSession;

								processMsg(u, audioData, m_udpAudioReceivers, m_udpAudioEncoder);
							}
							break;
						}
						case Mumble::Protocol::UDPMessageType::Ping: {
							ZoneScopedN(TracyConstants::UDP_PING_PROCESSING_ZONE);

							Mumble::Protocol::PingData pingData = m_udpDecoder.getPingData();
							if (!pingData.requestAdditionalInformation && !pingData.containsAdditionalInformation) {
								// At this point here, we only want to handle connectivity pings
								std::span< const Mumble::Protocol::byte > encodedPing =
									handlePing(m_udpDecoder, m_udpPingEncoder, false);

								QByteArray cache;
								sendMessage(*u, encodedPing.data(), static_cast< int >(encodedPing.size()), cache,
											true);
							}
							break;
						}
						case Mumble::Protocol::UDPMessageType::Video: {
							// Unreachable: UDPDecoder::decode returns false for Video, so getMessageType()
							// never yields it. Asserted rather than logged, matching msgUDPTunnel, so that it
							// fails loudly in a debug build if that ever stops being true instead of letting a
							// remote peer write to the log. Video arrives on its own channel and is relayed
							// by relayVideo() above, before this decoder is reached.
							assert(false);
							break;
						}
						case Mumble::Protocol::UDPMessageType::VideoNack: {
							// Unreachable for the same reason as Video: it travels only on the video channel,
							// handled in relayVideo(), and UDPDecoder::decode rejects it.
							assert(false);
							break;
						}
					}
				}
#ifdef Q_OS_UNIX
				fds[i].revents = 0;
#endif
			}
		}
	}
#ifdef Q_OS_WIN
	for (unsigned int i = 0; i < nfds - 1; ++i) {
		::WSAEventSelect(fds[i], nullptr, 0);
		CloseHandle(events[i]);
	}
#endif
}

bool Server::checkDecrypt(ServerUser *u, const unsigned char *encrypt, unsigned char *plain, unsigned int len) {
	ZoneScoped;

	QMutexLocker l(&u->qmCrypt);

	if (u->csCrypt->isValid() && u->csCrypt->decrypt(encrypt, plain, len)) {
		return true;
	}

	if (u->csCrypt->tLastGood.elapsed() > std::chrono::seconds(5)) {
		if (u->csCrypt->tLastRequest.elapsed() > std::chrono::seconds(5)) {
			u->csCrypt->tLastRequest.restart();
			emit reqSync(u->uiSession);
		}
	}
	return false;
}

void Server::sendMessage(ServerUser &u, const unsigned char *data, int len, QByteArray &cache, bool force) {
	ZoneScoped;

	if ((u.aiUdpFlag.loadRelaxed() == 1 || force) && (u.sUdpSocket != INVALID_SOCKET)) {
		// For a user who speaks video, one byte longer than the ciphertext: audio datagrams are prefixed
		// with their channel byte so the receiver can tell them from video before decrypting. Anyone else
		// gets the plain datagram every Mumble client expects. See ServerUser::m_videoCapable.
		const int channelBytes = u.m_videoCapable ? 1 : 0;
#if defined(__LP64__)
		// One per thread. This is reached from every virtual server's UDP thread and from the main thread
		// (voice tunnelled over TCP, see processMsg()), and the lock below is per recipient, so one shared
		// buffer could be reallocated by one sender while another was still encrypting into it or sending it.
		static thread_local std::vector< char > ebuffer;
		ebuffer.resize(static_cast< std::size_t >(len + 5 + 16));
		char *datagram = reinterpret_cast< char * >(
			((reinterpret_cast< quint64 >(ebuffer.data()) + 8) & static_cast< quint64 >(~7)) + 4);
#else
		std::vector< char > bufVec;
		bufVec.resize(static_cast< std::size_t >(len + 5));
		char *datagram = bufVec.data();
#endif
		char *buffer = datagram + channelBytes;

		if (channelBytes > 0) {
			datagram[0] = static_cast< char >(Mumble::Protocol::MEDIA_CHANNEL_AUDIO);
		}

		{
			QMutexLocker wl(&u.qmCrypt);

			if (!u.csCrypt->isValid()) {
				return;
			}

			if (!u.csCrypt->encrypt(reinterpret_cast< const unsigned char * >(data),
									reinterpret_cast< unsigned char * >(buffer), static_cast< unsigned int >(len))) {
				return;
			}
		}
#ifdef Q_OS_WIN
		DWORD dwFlow = 0;
		if (Meta::hQoS)
			QOSAddSocketToFlow(Meta::hQoS, u.sUdpSocket, reinterpret_cast< struct sockaddr * >(&u.saiUdpAddress),
							   QOSTrafficTypeVoice, QOS_NON_ADAPTIVE_FLOW, reinterpret_cast< PQOS_FLOWID >(&dwFlow));
#endif
#ifdef Q_OS_LINUX
		struct msghdr msg;
		struct iovec iov[1];

		iov[0].iov_base = datagram;
		iov[0].iov_len  = static_cast< unsigned int >(len + 4 + channelBytes);

		uint8_t controldata[CMSG_SPACE(std::max(sizeof(struct in6_pktinfo), sizeof(struct in_pktinfo)))];
		memset(controldata, 0, sizeof(controldata));

		memset(&msg, 0, sizeof(msg));
		msg.msg_name    = reinterpret_cast< struct sockaddr * >(&u.saiUdpAddress);
		msg.msg_namelen = static_cast< socklen_t >(
			(u.saiUdpAddress.ss_family == AF_INET6) ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
		msg.msg_iov        = iov;
		msg.msg_iovlen     = 1;
		msg.msg_control    = controldata;
		msg.msg_controllen = CMSG_SPACE((u.saiUdpAddress.ss_family == AF_INET6) ? sizeof(struct in6_pktinfo)
																				: sizeof(struct in_pktinfo));

		struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
		HostAddress tcpha(u.saiTcpLocalAddress);
		if (u.saiUdpAddress.ss_family == AF_INET6) {
			cmsg->cmsg_level            = IPPROTO_IPV6;
			cmsg->cmsg_type             = IPV6_PKTINFO;
			cmsg->cmsg_len              = CMSG_LEN(sizeof(struct in6_pktinfo));
			struct in6_pktinfo *pktinfo = reinterpret_cast< struct in6_pktinfo * >(CMSG_DATA(cmsg));
			memset(pktinfo, 0, sizeof(*pktinfo));
			memcpy(&pktinfo->ipi6_addr.s6_addr[0], tcpha.getByteRepresentation().data(),
				   sizeof(pktinfo->ipi6_addr.s6_addr));
		} else {
			cmsg->cmsg_level           = IPPROTO_IP;
			cmsg->cmsg_type            = IP_PKTINFO;
			cmsg->cmsg_len             = CMSG_LEN(sizeof(struct in_pktinfo));
			struct in_pktinfo *pktinfo = reinterpret_cast< struct in_pktinfo * >(CMSG_DATA(cmsg));
			memset(pktinfo, 0, sizeof(*pktinfo));
			if (tcpha.isV6())
				return;
			pktinfo->ipi_spec_dst.s_addr = tcpha.toIPv4();
		}


		::sendmsg(u.sUdpSocket, &msg, 0);
#else
#	ifdef Q_OS_WIN
		using size_type = int;
#	else
		using size_type = std::size_t;
#	endif
		::sendto(u.sUdpSocket, datagram, static_cast< size_type >(len + 4 + channelBytes), 0,
				 reinterpret_cast< struct sockaddr * >(&u.saiUdpAddress),
				 (u.saiUdpAddress.ss_family == AF_INET6) ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
#endif
#ifdef Q_OS_WIN
		if (Meta::hQoS && dwFlow)
			QOSRemoveSocketFromFlow(Meta::hQoS, 0, dwFlow, 0);
#else
#endif
	} else {
		if (cache.isEmpty())
			cache = QByteArray(reinterpret_cast< const char * >(data), len);
		emit tcpTransmit(cache, u.uiSession);
	}
}

void Server::addListener(QHash< ServerUser *, VolumeAdjustment > &listeners, ServerUser &user, const Channel &channel) {
	const VolumeAdjustment &volumeAdjustment =
		m_channelListenerManager.getListenerVolumeAdjustment(user.uiSession, channel.iId);

	auto it = listeners.find(&user);

	if (it == listeners.end() || it->factor < volumeAdjustment.factor) {
		listeners[&user] = volumeAdjustment;
	}
}

void Server::processMsg(ServerUser *u, Mumble::Protocol::AudioData audioData, AudioReceiverBuffer &buffer,
						Mumble::Protocol::UDPAudioEncoder< Mumble::Protocol::Role::Server > &encoder) {
	ZoneScoped;

	// Note that in this function we never have to acquire a read-lock on qrwlVoiceThread
	// as all places that call this function will hold that lock at the point of calling
	// this function.
	// This function is currently called from Server::msgUDPTunnel, Server::run and
	// Server::message
	if (u->sState != ServerUser::Authenticated || u->bMute || u->bSuppress || u->bSelfMute)
		return;

	// Check the voice data rate limit.
	{
		BandwidthRecord *bw = &u->bwr;

		// IP + UDP + Crypt + Data
		const std::size_t packetsize = 20 + 8 + 4 + audioData.payload.size();

		if (!bw->addFrame(static_cast< int >(packetsize), iMaxBandwidth / 8)) {
			// Suppress packet.
			return;
		}
	}

	buffer.clear();

	if (audioData.targetOrContext == Mumble::Protocol::ReservedTargetIDs::SERVER_LOOPBACK) {
		buffer.forceAddReceiver(*u, Mumble::Protocol::AudioContext::NORMAL, audioData.containsPositionalData);
	} else if (audioData.targetOrContext == Mumble::Protocol::ReservedTargetIDs::REGULAR_SPEECH) {
		Channel *c = u->cChannel;

		// Send audio to all users that are listening to the channel
		for (unsigned int currentSession : m_channelListenerManager.getListenersForChannel(c->iId)) {
			ServerUser *pDst = static_cast< ServerUser * >(qhUsers.value(currentSession));
			if (pDst) {
				buffer.addReceiver(*u, *pDst, Mumble::Protocol::AudioContext::LISTEN, audioData.containsPositionalData,
								   m_channelListenerManager.getListenerVolumeAdjustment(pDst->uiSession, c->iId));
			}
		}

		// Send audio to all users in the same channel
		for (User *p : c->qlUsers) {
			ServerUser *pDst = static_cast< ServerUser * >(p);

			buffer.addReceiver(*u, *pDst, Mumble::Protocol::AudioContext::NORMAL, audioData.containsPositionalData);
		}

		// Send audio to all linked channels the user has speak-permission
		if (!c->qhLinks.isEmpty()) {
			QSet< Channel * > chans = c->allLinks();
			chans.remove(c);

			QMutexLocker qml(&qmCache);

			for (Channel *l : chans) {
				if (ChanACL::hasPermission(u, l, ChanACL::Speak, &acCache)) {
					// Send the audio stream to all users that are listening to the linked channel
					for (unsigned int currentSession : m_channelListenerManager.getListenersForChannel(l->iId)) {
						ServerUser *pDst = static_cast< ServerUser * >(qhUsers.value(currentSession));
						if (pDst) {
							buffer.addReceiver(
								*u, *pDst, Mumble::Protocol::AudioContext::LISTEN, audioData.containsPositionalData,
								m_channelListenerManager.getListenerVolumeAdjustment(pDst->uiSession, l->iId));
						}
					}

					// Send audio to users in the linked channel
					for (User *p : l->qlUsers) {
						ServerUser *pDst = static_cast< ServerUser * >(p);

						buffer.addReceiver(*u, *pDst, Mumble::Protocol::AudioContext::NORMAL,
										   audioData.containsPositionalData);
					}
				}
			}
		}
	} else if (u->qmTargets.contains(static_cast< int >(audioData.targetOrContext))) { // Whisper/Shout
		const WhisperTargetCache *cache = nullptr;

		if (auto it = u->qmTargetCache.find(static_cast< int >(audioData.targetOrContext));
			it != u->qmTargetCache.end()) {
			ZoneScopedN(TracyConstants::AUDIO_WHISPER_CACHE_STORE);

			cache = &(*it);
		} else {
			ZoneScopedN(TracyConstants::AUDIO_WHISPER_CACHE_CREATE);

			const unsigned int uiSession = u->uiSession;
			qrwlVoiceThread.unlock();
			qrwlVoiceThread.lockForWrite();

			if (u != qhUsers.value(uiSession, nullptr)) {
				return;
			}

			// Create cache entry for the given target
			// Note: We have to compute the cache entry and add it to the user's cache store in an atomic
			// transaction (ensured by the lock) to avoid running into situations in which a user from the cache
			// gets deleted without this particular cache entry being purged (which happens, if the cache entry is
			// in the store at the point of deleting the user).
			const WhisperTarget &wt     = u->qmTargets.value(static_cast< int >(audioData.targetOrContext));
			WhisperTargetCache newCache = createWhisperTargetCacheFor(*u, wt);

			u->qmTargetCache.insert(static_cast< int >(audioData.targetOrContext), std::move(newCache));


			qrwlVoiceThread.unlock();
			qrwlVoiceThread.lockForRead();

			if (u != qhUsers.value(uiSession, nullptr)) {
				return;
			}

			it = u->qmTargetCache.find(static_cast< int >(audioData.targetOrContext));
			if (it == u->qmTargetCache.end()) {
				return;
			}

			cache = &(*it);
		}

		assert(cache);
		if (!cache) {
			// Shouldn't happen
			return;
		}

		// These users receive the audio because someone is shouting to their channel
		for (ServerUser *pDst : cache->channelTargets) {
			buffer.addReceiver(*u, *pDst, Mumble::Protocol::AudioContext::SHOUT, audioData.containsPositionalData);
		}
		// These users receive audio because someone is whispering to them
		for (ServerUser *pDst : cache->directTargets) {
			buffer.addReceiver(*u, *pDst, Mumble::Protocol::AudioContext::WHISPER, audioData.containsPositionalData);
		}
		// These users receive audio because someone is sending audio to one of their listeners
		QHashIterator< ServerUser *, VolumeAdjustment > it(cache->listeningTargets);
		while (it.hasNext()) {
			it.next();
			ServerUser *user                         = it.key();
			const VolumeAdjustment &volumeAdjustment = it.value();

			buffer.addReceiver(*u, *user, Mumble::Protocol::AudioContext::LISTEN, audioData.containsPositionalData,
							   volumeAdjustment);
		}
	}

	ZoneNamedN(__tracy_scoped_zone2, TracyConstants::AUDIO_SENDOUT_ZONE, true);

	buffer.preprocessBuffer();

	bool isFirstIteration = true;
	QByteArray tcpCache;
	for (bool includePositionalData : { true, false }) {
		std::vector< AudioReceiver > &receiverList = buffer.getReceivers(includePositionalData);

		audioData.containsPositionalData = includePositionalData && audioData.containsPositionalData;

		if (!audioData.containsPositionalData) {
			encoder.dropPositionalData();
		}

		// Note: The receiver-ranges are determined in such a way, that they are all going to receive the exact
		// same audio packet.
		ReceiverRange< std::vector< AudioReceiver >::iterator > currentRange =
			AudioReceiverBuffer::getReceiverRange(receiverList.begin(), receiverList.end());

		while (currentRange.begin != currentRange.end) {
			// Setup encoder for this range
			if (isFirstIteration
				|| !Mumble::Protocol::protocolVersionsAreCompatible(encoder.getProtocolVersion(),
																	currentRange.begin->getReceiver().m_version)) {
				ZoneScopedN(TracyConstants::AUDIO_ENCODE);

				encoder.setProtocolVersion(currentRange.begin->getReceiver().m_version);

				// We have to re-encode the "fixed" part of the audio message. If it does not fit, nothing of
				// this packet can be sent to anyone.
				if (!encoder.prepareAudioPacket(audioData)) {
					return;
				}

				if (audioData.containsPositionalData) {
					encoder.addPositionalData(audioData);
				}

				isFirstIteration = false;
			}

			audioData.targetOrContext  = currentRange.begin->getContext();
			audioData.volumeAdjustment = currentRange.begin->getVolumeAdjustment();

			// Update data
			TracyCZoneN(__tracy_zone, TracyConstants::AUDIO_UPDATE, true);
			std::span< const Mumble::Protocol::byte > encodedPacket = encoder.updateAudioPacket(audioData);
			TracyCZoneEnd(__tracy_zone);

			// Clear TCP cache
			tcpCache.clear();

			// Send encoded packet to all receivers of this range
			for (auto it = currentRange.begin; it != currentRange.end; ++it) {
				sendMessage(it->getReceiver(), encodedPacket.data(), static_cast< int >(encodedPacket.size()),
							tcpCache);
			}

			// Find next range
			currentRange = AudioReceiverBuffer::getReceiverRange(currentRange.end, receiverList.end());
		}
	}
}

void Server::relayVideo(ServerUser *sender, const Mumble::Protocol::byte *datagram, std::size_t len) {
	ZoneScoped;

	std::vector< Mumble::Protocol::byte > plaintext;

	{
		QMutexLocker l(&sender->qmCrypt);

		if (!sender->videoCrypt.isValid()
			|| sender->videoCrypt.decrypt(std::span< const Mumble::Protocol::byte >(datagram, len), plaintext)
				   != Mumble::Protocol::VideoCryptState::Result::Ok) {
			return;
		}
	}

	if (plaintext.size() >= 2
		&& plaintext[0] == static_cast< Mumble::Protocol::byte >(Mumble::Protocol::UDPMessageType::VideoNack)) {
		relayVideoNack(sender, plaintext);
		return;
	}

	// The routing decision needs the stream id, so the relay does have to look inside. The payload is
	// left untouched: only the sender's session is stamped, by appending it, which Protobuf's
	// last-occurrence-wins rule for singular scalars makes valid.
	if (plaintext.size() < 2
		|| plaintext[0] != static_cast< Mumble::Protocol::byte >(Mumble::Protocol::UDPMessageType::Video)) {
		return;
	}

	m_relayedVideo.Clear();

	if (!m_relayedVideo.ParseFromArray(plaintext.data() + 1, static_cast< int >(plaintext.size() - 1))) {
		return;
	}

	// A client claiming to be someone else is refused rather than corrected, so that the mismatch shows
	// up as its own stream failing instead of quietly appearing under another user's name.
	if (m_relayedVideo.sender_session() != 0 && m_relayedVideo.sender_session() != sender->uiSession) {
		return;
	}

	// Whether this stream is sound rather than a picture, which decides whether the voice controls
	// apply to it. Checked here, on every datagram, rather than only when the stream was announced,
	// because mute and deafen are applied in the middle of a share: a moderator muting someone has to
	// silence the share they are already sending, not merely prevent the next one.
	const bool carriesAudio = videoStreamCarriesAudio(sender->uiSession, m_relayedVideo.stream_id());

	if (carriesAudio && !mayTransmitStreamAudio(sender)) {
		return;
	}

	std::vector< unsigned int > recipients = m_videoRouter.subscribersOf(sender->uiSession, m_relayedVideo.stream_id());

	// A fragment re-sent in answer to a VideoNack names the viewer who asked (Video.requester_session) and goes
	// to that viewer alone, and only while they still receive the stream: nobody else asked for it. Relayed to
	// everyone, as every re-send was before the field existed, one viewer's losses - or one viewer asking on
	// purpose - cost every other viewer the same bytes again. A sender predating the field leaves it unset,
	// and its re-sends still go to everyone.
	if (const unsigned int requester = m_relayedVideo.requester_session(); requester != 0) {
		if (std::find(recipients.begin(), recipients.end(), requester) == recipients.end()) {
			return;
		}
		recipients.assign(1, requester);
	}

	if (recipients.empty()) {
		return;
	}

	// Enforce the per-stream bandwidth ceiling the server advertises (iVideoBandwidth). A sender's
	// announced target_bandwidth is clamped to it (msgVideoState), but nothing stops a sender ignoring its
	// own target and simply transmitting faster; without a meter here, the only bound on what one stream
	// costs every viewer and the server's uplink was the sender behaving. A leaky bucket rather than bwr's
	// sliding-sample average because a video frame's fragments arrive back to back - a keyframe is a burst
	// by nature - so the rate must be judged over roughly a second, not per packet, or every keyframe would
	// be dropped. The bucket drains at the byte rate and is deep enough to pass a keyframe burst yet cap how
	// much a flood gets through before the drain catches up. Per stream, keyed by stream id, as the setting
	// is: a user's camera, screen and screen-audio each get their own.
	//
	// Locking: this inserts into and mutates sender->m_videoStreamBandwidth from the UDP thread under the
	// read lock. It is safe for the same reason noteRelayed() is (see VideoRouter.h): the only other
	// accessors - msgVideoState, endStaleVideoStreams, removeUser - run on the main thread under the write
	// lock, which excludes this thread, and the UDP thread is single, so no two inserts race.
	if (iVideoBandwidth > 0) {
		const unsigned int bytesPerSec = static_cast< unsigned int >(iVideoBandwidth / 8);
		// At least half a megabyte of depth so a single large keyframe always clears even when the ceiling
		// is set low, while the sustained rate still converges on bytesPerSec.
		const unsigned int burst = std::max< unsigned int >(bytesPerSec, 512u * 1024u);
		auto bucket              = sender->m_videoStreamBandwidth
						  .try_emplace(static_cast< unsigned int >(m_relayedVideo.stream_id()), bytesPerSec, burst)
						  .first;

		if (bucket->second.ratelimit(static_cast< int >(len))) {
			return;
		}
	}

	// The liveness signal endStaleVideoStreams() judges silence against - see there and
	// VideoRouter::noteRelayed(). Recorded only once there is actually somewhere to relay to, matching
	// noteRelayed()'s own contract.
	m_videoRouter.noteRelayed(sender->uiSession, m_relayedVideo.stream_id(),
							  tUptime.elapsed< std::chrono::milliseconds >().count());

	// Stamp the sender by appending field 1. Cheaper than reserialising, and the fragment budget already
	// reserves room for it.
	if (m_relayedVideo.sender_session() == 0) {
		plaintext.push_back(0x08);

		unsigned int session = sender->uiSession;

		while (session >= 0x80) {
			plaintext.push_back(static_cast< Mumble::Protocol::byte >((session & 0x7F) | 0x80));
			session >>= 7;
		}

		plaintext.push_back(static_cast< Mumble::Protocol::byte >(session));
	}

	std::vector< Mumble::Protocol::byte > outgoing;

	for (unsigned int session : recipients) {
		ServerUser *recipient = qhUsers.value(session);

		if (!recipient || recipient->sUdpSocket == INVALID_SOCKET) {
			// No UDP path to this user. Video is not tunnelled over TCP: it would head-of-line block the
			// control channel, and the sender has no way to slow down for one recipient.
			//
			// Deliberately not gated on aiUdpFlag: that flag is raised only by valid UDP *audio* from
			// the user, so it is 0 for anyone who has not spoken since connecting - and a viewer
			// watching a share in silence is the normal case, not the exception. A UDP-identified
			// peer (sUdpSocket set) has already proven the path with encrypted pings, which is the
			// most video can ask for given that it never falls back to TCP anyway.
			continue;
		}

		if (carriesAudio) {
			if (!mayHearStreamAudio(recipient)) {
				// Deafened, by themselves or by a moderator. A deafened user hears no voice and must hear
				// no share audio either, whatever they have subscribed to.
				continue;
			}

			// Share audio is sound, so it obeys the same linked-channel Speak rule as voice. A listener in
			// a channel other than the sender's is reachable only because the channels are linked and they
			// may see the video (mayReceiveVideo checks Enter + ReceiveVideo in the sender's channel). Voice
			// into a linked channel additionally requires the speaker to hold Speak there (see Server::run);
			// without the same gate here, a user could route audio into a linked channel their voice could
			// not reach. The sender's own channel needs no check: bSuppress already mirrors their Speak
			// there, and mayTransmitStreamAudio() refused the stream above if it was unset.
			if (recipient->cChannel != sender->cChannel
				&& (!recipient->cChannel || !hasPermission(sender, recipient->cChannel, ChanACL::Speak))) {
				continue;
			}
		}

		sendVideoPlaintext(recipient, plaintext, outgoing);
	}
}

void Server::sendVideoPlaintext(ServerUser *recipient, const std::vector< Mumble::Protocol::byte > &plaintext,
								std::vector< Mumble::Protocol::byte > &outgoing) {
	bool renew = false;

	{
		QMutexLocker l(&recipient->qmCrypt);

		// Re-encrypted per recipient, because each holds its own sequence space and its own key.
		if (!recipient->videoCrypt.isValid() || !recipient->videoCrypt.encrypt(plaintext, outgoing)) {
			return;
		}

		// The sequence is the nonce, so it stops rather than wraps, and once it had stopped this user received
		// no video until they reconnected. A sharer they watch could get there in hours by streaming tiny
		// datagrams at the bandwidth limit. So well before the end the user is given fresh keys, which start
		// the sequence again - asked for once, on the main thread, which owns the TCP connection they go over.
		renew = recipient->videoCrypt.nextSequence() >= iVideoRekeySequence
				&& !recipient->m_mediaKeyRenewalPending.exchange(true);
	}

	if (renew) {
		const unsigned int session = recipient->uiSession;
		QCoreApplication::instance()->postEvent(this, new ExecEvent([this, session]() { renewMediaKeys(session); }));
	}

#ifdef Q_OS_LINUX
	// Sent with the same IP_PKTINFO discipline as Server::sendMessage. A bare sendto leaves the
	// source address to the kernel's route lookup, which on a multihomed host (a VPN tunnel, a
	// second interface) may pick an address other than the one the client is talking to - and a
	// flow-tracking middlebox between us and the client then drops the datagram as not belonging
	// to the client's flow. The client's own datagrams all target the address its TCP connection
	// terminates on, so that is the one source it is guaranteed to be able to receive from.
	struct msghdr msg;
	struct iovec iov[1];

	iov[0].iov_base = outgoing.data();
	iov[0].iov_len  = outgoing.size();

	uint8_t controldata[CMSG_SPACE(std::max(sizeof(struct in6_pktinfo), sizeof(struct in_pktinfo)))];
	memset(controldata, 0, sizeof(controldata));

	memset(&msg, 0, sizeof(msg));
	msg.msg_name    = reinterpret_cast< struct sockaddr * >(&recipient->saiUdpAddress);
	msg.msg_namelen = static_cast< socklen_t >(
		(recipient->saiUdpAddress.ss_family == AF_INET6) ? sizeof(struct sockaddr_in6) : sizeof(struct sockaddr_in));
	msg.msg_iov        = iov;
	msg.msg_iovlen     = 1;
	msg.msg_control    = controldata;
	msg.msg_controllen = CMSG_SPACE((recipient->saiUdpAddress.ss_family == AF_INET6) ? sizeof(struct in6_pktinfo)
																					 : sizeof(struct in_pktinfo));

	struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
	HostAddress tcpha(recipient->saiTcpLocalAddress);
	if (recipient->saiUdpAddress.ss_family == AF_INET6) {
		cmsg->cmsg_level            = IPPROTO_IPV6;
		cmsg->cmsg_type             = IPV6_PKTINFO;
		cmsg->cmsg_len              = CMSG_LEN(sizeof(struct in6_pktinfo));
		struct in6_pktinfo *pktinfo = reinterpret_cast< struct in6_pktinfo * >(CMSG_DATA(cmsg));
		memset(pktinfo, 0, sizeof(*pktinfo));
		memcpy(&pktinfo->ipi6_addr.s6_addr[0], tcpha.getByteRepresentation().data(),
			   sizeof(pktinfo->ipi6_addr.s6_addr));
	} else {
		cmsg->cmsg_level           = IPPROTO_IP;
		cmsg->cmsg_type            = IP_PKTINFO;
		cmsg->cmsg_len             = CMSG_LEN(sizeof(struct in_pktinfo));
		struct in_pktinfo *pktinfo = reinterpret_cast< struct in_pktinfo * >(CMSG_DATA(cmsg));
		memset(pktinfo, 0, sizeof(*pktinfo));
		if (tcpha.isV6()) {
			return;
		}
		pktinfo->ipi_spec_dst.s_addr = tcpha.toIPv4();
	}

	::sendmsg(recipient->sUdpSocket, &msg, 0);
#else
#	ifdef Q_OS_WIN
	using size_type = int;
#	else
	using size_type = std::size_t;
#	endif
	::sendto(recipient->sUdpSocket, reinterpret_cast< const char * >(outgoing.data()),
			 static_cast< size_type >(outgoing.size()), 0,
			 reinterpret_cast< struct sockaddr * >(&recipient->saiUdpAddress),
			 static_cast< socklen_t >((recipient->saiUdpAddress.ss_family == AF_INET6) ? sizeof(struct sockaddr_in6)
																					   : sizeof(struct sockaddr_in)));
#endif
}

void Server::relayVideoNack(ServerUser *requester, const std::vector< Mumble::Protocol::byte > &plaintext) {
	// Requests per second per requester, at most. A receiver batches everything it is missing into one
	// request per stream per 10 ms tick, so real loss stays far below this.
	constexpr unsigned int MAX_NACKS_PER_SECOND = 100;

	m_relayedNack.Clear();
	if (!m_relayedNack.ParseFromArray(plaintext.data() + 1, static_cast< int >(plaintext.size() - 1))
		|| m_relayedNack.units_size() == 0) {
		return;
	}

	const quint64 nowMsec = static_cast< quint64 >(tUptime.elapsed< std::chrono::milliseconds >().count());
	NackBudget &budget    = m_videoNackBudget[requester->uiSession];
	if (nowMsec - budget.windowStartMsec >= 1000) {
		budget.windowStartMsec = nowMsec;
		budget.count           = 0;
	}
	if (++budget.count > MAX_NACKS_PER_SECOND) {
		return;
	}

	const unsigned int senderSession = m_relayedNack.sender_session();
	ServerUser *sender               = qhUsers.value(senderSession);
	if (!sender || sender == requester || sender->sUdpSocket == INVALID_SOCKET) {
		return;
	}

	// Only someone actually receiving the stream may ask for parts of it again - otherwise this would be a
	// way to make a sender transmit what nobody is watching.
	const std::vector< unsigned int > subscribers =
		m_videoRouter.subscribersOf(senderSession, m_relayedNack.stream_id());
	if (std::find(subscribers.begin(), subscribers.end(), requester->uiSession) == subscribers.end()) {
		return;
	}

	// And "actually receiving" has to mean the same thing here as in relayVideo, or the rule leaks through
	// this path. A deafened subscriber is sent none of a stream's audio fragments, so every unit of it has
	// a permanent gap and its receiver asks for all of them, forever. The sender would re-send them all for
	// nothing, since relayVideo withholds them from a deafened requester - and a sender predating
	// Video.requester_session leaves its re-sends unmarked, so relayVideo would hand the duplicates to every
	// other subscriber instead, a request for something the requester may not have, answered at everyone
	// else's expense.
	if (videoStreamCarriesAudio(senderSession, m_relayedNack.stream_id()) && !mayHearStreamAudio(requester)) {
		return;
	}

	// Bounds what one request can make a sender re-send: each unit once, each fragment of it once, and no more
	// than MAX_VIDEO_NACK_UNITS units. A sender re-sends whatever is named, duplicates included, and a sender
	// predating Video.requester_session has every fragment it re-sends relayed to every viewer, so an unchecked
	// request let one viewer multiply a stream for all of them. A sender of this release checks again, limits
	// what it re-sends to any one requester, and marks each re-send for the requester alone.
	if (!Mumble::Protocol::sanitizeVideoNack(m_relayedNack)) {
		return;
	}
	m_relayedNack.set_requester_session(requester->uiSession);

	std::vector< Mumble::Protocol::byte > forwarded(1 + m_relayedNack.ByteSizeLong());
	forwarded[0] = static_cast< Mumble::Protocol::byte >(Mumble::Protocol::UDPMessageType::VideoNack);
	if (!m_relayedNack.SerializeToArray(forwarded.data() + 1, static_cast< int >(forwarded.size() - 1))) {
		return;
	}

	std::vector< Mumble::Protocol::byte > outgoing;
	sendVideoPlaintext(sender, forwarded, outgoing);
}

bool Server::videoStreamCarriesAudio(unsigned int senderSession, unsigned int streamID) const {
	const auto announcement = m_videoAnnouncements.find(std::make_pair(senderSession, streamID));

	if (announcement == m_videoAnnouncements.end()) {
		return false;
	}

	return announcement->second.codec() == MumbleProto::VideoState_Codec_OpusAudio;
}

bool Server::mayTransmitStreamAudio(const ServerUser *sender) {
	// The same three flags Server::run checks before accepting a voice packet.
	return sender && !sender->bMute && !sender->bSuppress && !sender->bSelfMute;
}

bool Server::mayHearStreamAudio(const ServerUser *subscriber) {
	// The same two AudioReceiverBuffer checks before adding a voice receiver.
	return subscriber && !subscriber->bDeaf && !subscriber->bSelfDeaf;
}

bool Server::mayShareVideo(unsigned int senderSession) {
	ServerUser *sender = qhUsers.value(senderSession);

	// Speaking video is part of being allowed to share it. See mayReceiveVideo.
	if (!sender || !sender->m_videoCapable || !sender->cChannel) {
		return false;
	}

	return hasPermission(sender, sender->cChannel, ChanACL::ShareVideo);
}

bool Server::mayReceiveVideo(unsigned int subscriberSession, unsigned int senderSession) {
	ServerUser *subscriber = qhUsers.value(subscriberSession);
	ServerUser *sender     = qhUsers.value(senderSession);

	if (!subscriber || !sender || !sender->cChannel) {
		return false;
	}

	// A client that did not advertise video is never offered it. This is the one check every path goes
	// through - the relay of a VideoState, its replay to a client that joins later, the announcements and
	// withdrawals when someone changes channel, subscriptions and the relay itself - so a stock Mumble
	// client is never sent a video message it would not understand, nor a video datagram its unframed
	// UDP could not carry.
	if (!subscriber->m_videoCapable) {
		return false;
	}

	// Evaluated against the channel the sender is in *now*, not the one they were in when the
	// subscription was made. Both parties move, and the question a receiver is really asking is "may I
	// see what is happening in that room", which only that channel can answer.
	//
	// And "that room" is taken literally, as it is for voice: the subscriber has to actually be in the
	// sender's channel, or in one linked to it. Permission to enter a room is not the same as being in
	// it - on a default server everyone may enter everywhere, and judging by permission alone put every
	// stream on the server in front of every user on it regardless of channel.
	if (!subscriber->cChannel) {
		return false;
	}

	if (subscriber->cChannel != sender->cChannel && !sender->cChannel->allLinks().contains(subscriber->cChannel)) {
		return false;
	}

	// Enter is required as well as ReceiveVideo, so that video can never reach somewhere its recipient
	// could not go and simply listen.
	return hasPermission(subscriber, sender->cChannel, ChanACL::Enter)
		   && hasPermission(subscriber, sender->cChannel, ChanACL::ReceiveVideo);
}

Server::VideoVisibility Server::videoVisibilityFor(ServerUser *user) {
	VideoVisibility visibility;

	if (!user) {
		return visibility;
	}

	for (const auto &entry : m_videoAnnouncements) {
		const unsigned int sender = entry.first.first;

		if (sender == user->uiSession) {
			std::set< unsigned int > &viewers = visibility.viewers[entry.first];

			for (ServerUser *other : qhUsers) {
				if (other == user || other->sState != ServerUser::Authenticated) {
					continue;
				}

				if (mayReceiveVideo(other->uiSession, sender)) {
					viewers.insert(other->uiSession);
				}
			}
		} else if (mayReceiveVideo(user->uiSession, sender)) {
			visibility.receivable.insert(entry.first);
		}
	}

	return visibility;
}

void Server::syncVideoVisibility(ServerUser *user, const VideoVisibility &before) {
	if (!user || user->sState != ServerUser::Authenticated) {
		return;
	}

	const VideoVisibility after = videoVisibilityFor(user);

	const auto endOfStream = [](const std::pair< unsigned int, unsigned int > &key) {
		MumbleProto::VideoState end;
		end.set_session(key.first);
		end.set_stream_id(key.second);
		end.set_active(false);

		return end;
	};

	// Streams from other people the mover can no longer see are ended for it, and ones it can now see
	// are announced to it as though they had just started. The former matters as much as the latter: a
	// stream the client is merely previewing, unwatched, holds no subscription for revalidation to drop,
	// so nothing else would ever tell it the placeholder is for a stream it cannot watch any more.
	for (const auto &key : before.receivable) {
		if (after.receivable.find(key) == after.receivable.end()) {
			sendMessage(user, endOfStream(key));
		}
	}

	for (const auto &key : after.receivable) {
		if (before.receivable.find(key) == before.receivable.end()) {
			const auto announcement = m_videoAnnouncements.find(key);

			if (announcement != m_videoAnnouncements.end()) {
				sendMessage(user, announcement->second);
			}
		}
	}

	// The mover's own streams that ended during the move: moving somewhere they may not share ends them
	// (revalidateVideoSubscriptions), which tells whoever can see the mover now. Whoever could see the streams
	// before is told here, or they keep showing a stream that is gone.
	for (const auto &entry : before.viewers) {
		if (after.viewers.find(entry.first) != after.viewers.end()) {
			continue;
		}

		for (const unsigned int session : entry.second) {
			ServerUser *viewer = qhUsers.value(session);

			if (viewer && !mayReceiveVideo(session, user->uiSession)) {
				sendMessage(viewer, endOfStream(entry.first));
			}
		}
	}

	// The mover's own streams, seen from everyone else's side.
	for (const auto &entry : after.viewers) {
		const auto announcement = m_videoAnnouncements.find(entry.first);

		if (announcement == m_videoAnnouncements.end()) {
			continue;
		}

		const auto previous = before.viewers.find(entry.first);
		static const std::set< unsigned int > none;
		const std::set< unsigned int > &viewersBefore = previous == before.viewers.end() ? none : previous->second;

		for (const unsigned int session : viewersBefore) {
			if (entry.second.find(session) == entry.second.end()) {
				if (ServerUser *viewer = qhUsers.value(session)) {
					sendMessage(viewer, endOfStream(entry.first));
				}
			}
		}

		for (const unsigned int session : entry.second) {
			if (viewersBefore.find(session) == viewersBefore.end()) {
				if (ServerUser *viewer = qhUsers.value(session)) {
					sendMessage(viewer, announcement->second);
				}
			}
		}
	}
}

void Server::log(ServerUser *u, const QString &str) const {
	QString msg = QString("<%1:%2(%3)> %4").arg(QString::number(u->uiSession), u->qsName, QString::number(u->iId), str);
	log(msg);
}

void Server::log(const QString &msg) const {
	if (meta->assumedDBState == DBState::Normal && Meta::mp->iLogDays >= 0) {
		// New philosophy is that DB access can't be considered const, but old code requires this function
		// to be const. Thus, we require a const_cast here.
		const_cast< DBWrapper & >(m_dbWrapper).logMessage(iServerNum, msg.toStdString());
	}

	qWarning("%u => %s", iServerNum, msg.toUtf8().constData());
}

void Server::newClient() {
	SslServer *ss = qobject_cast< SslServer * >(sender());
	if (!ss)
		return;
	forever {
		QSslSocket *sock = ss->nextPendingSSLConnection();
		if (!sock)
			return;

		QHostAddress adr = sock->peerAddress();

		if (meta->banCheck(adr)) {
			log(QString("Ignoring connection: %1 (Global ban)")
					.arg(addressToString(sock->peerAddress(), sock->peerPort())));
			sock->disconnectFromHost();
			sock->deleteLater();
			return;
		}

		HostAddress ha(adr);

		// Get rid of expired bans
		std::size_t nBans = m_bans.size();
		m_bans.erase(std::partition(m_bans.begin(), m_bans.end(), [](const Ban &ban) { return !ban.isExpired(); }),
					 m_bans.end());

		if (m_bans.size() != nBans) {
			// Save changed bans
			m_dbWrapper.saveBans(iServerNum, m_bans);
		}

		for (const Ban &ban : m_bans) {
			if (ban.hasValidIP() && ban.haAddress.match(ha, static_cast< unsigned int >(ban.iMask))) {
				log(QString("Ignoring connection: %1, Reason: %2, Username: %3, Hash: %4 (Server ban)")
						.arg(addressToString(sock->peerAddress(), sock->peerPort()), ban.qsReason, ban.qsUsername,
							 ban.qsHash));
				sock->disconnectFromHost();
				sock->deleteLater();
				return;
			}
		}

#ifdef Q_OS_MAC
		// One unexpected behavior of Qt's SSL backend is: it will add the key pair
		// it uses in a connection into the default keychain, and when access the private
		// key afterwards, a pop up will show up asking for user's permission.
		// In some case (OS X 10.15.5), this pop up will be suppressed somehow and no private
		// key is returned.
		// This env variable will avoid Qt directly adding the key pair into the default keychain,
		// using a temporary keychain instead.
		// See #4298 and https://codereview.qt-project.org/c/qt/qtbase/+/184243
		EnvUtils::setenv("QT_SSL_USE_TEMPORARY_KEYCHAIN", "1");
#endif
		sock->setPrivateKey(qskKey);
		sock->setLocalCertificate(qscCert);

		QSslConfiguration config;
		config = sock->sslConfiguration();

		// Treat the leaf certificate as a root.
		// This shouldn't strictly be necessary,
		// and is a left-over from early on.
		// Perhaps it is necessary for self-signed
		// certs?
		config.addCaCertificate(qscCert);

		// Add CA certificates specified via
		// murmur.ini's sslCA option.
		config.addCaCertificates(Meta::mp->qlCA);

		// Add intermediate CAs found in the PEM
		// bundle used for this server's certificate.
		config.addCaCertificates(qlIntermediates);

		config.setCiphers(Meta::mp->qlCiphers);
#if defined(USE_QSSLDIFFIEHELLMANPARAMETERS)
		config.setDiffieHellmanParameters(qsdhpDHParams);
#endif
		sock->setSslConfiguration(config);

		if (qqIds.isEmpty()) {
			log(QString("Session ID pool (%1) empty, rejecting connection").arg(iMaxUsers));
			sock->disconnectFromHost();
			sock->deleteLater();
			return;
		}

		ServerUser *u = new ServerUser(this, sock);
		u->haAddress  = ha;
		HostAddress(sock->localAddress()).toSockaddr(&u->saiTcpLocalAddress);

		if (rollingStatsWindow >= 10) {
			// Note: We use a minimum rolling window of 10 seconds.
			// Anything lower would be pretty meaningless anyway and
			// probably increase server load significantly.
			u->csCrypt->m_rollingStatsEnabled = true;
			u->csCrypt->m_rollingWindow       = std::chrono::seconds(rollingStatsWindow);
		}

		connect(u, &ServerUser::connectionClosed, this, &Server::connectionClosed);
		connect(u, SIGNAL(message(Mumble::Protocol::TCPMessageType, const QByteArray &)), this,
				SLOT(message(Mumble::Protocol::TCPMessageType, const QByteArray &)));
		connect(u, &ServerUser::handleSslErrors, this, &Server::sslError);
		connect(u, &ServerUser::encrypted, this, &Server::encrypted);

		// Keep track of the connection until it authenticates, so that a connection that lingers
		// without ever authenticating can be dropped instead of occupying memory indefinitely.
		m_pendingConnections.insert(u);
		if (handshakeTimeout > std::chrono::seconds(0) && !m_handshakeTimeoutTimer.isActive()) {
			// Sweep a few times within the deadline, but don't busy-poll for very long deadlines.
			const std::chrono::milliseconds interval =
				std::max(std::chrono::milliseconds(1000),
						 std::min(std::chrono::milliseconds(15000),
								  std::chrono::duration_cast< std::chrono::milliseconds >(handshakeTimeout) / 2));
			m_handshakeTimeoutTimer.start(interval);
		}

		log(u, QString("New connection: %1").arg(addressToString(sock->peerAddress(), sock->peerPort())));

		u->setToS();

#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
		sock->setProtocol(QSsl::TlsV1_2OrLater);
#else
		sock->setProtocol(QSsl::TlsV1_0OrLater);
#endif
		sock->startServerEncryption();

		meta->successfulConnectionFrom(adr);
	}
}

void Server::encrypted() {
	ServerUser *uSource = qobject_cast< ServerUser * >(sender());

	MumbleProto::Version mpv;
	MumbleProto::setVersion(mpv, Version::get());
	if (Meta::mp->bSendVersion) {
		mpv.set_release(u8(Version::getRelease()));
		mpv.set_os(u8(meta->qsOS));
		mpv.set_os_version(u8(meta->qsOSVersion));
	}
	sendMessage(uSource, mpv);

	QList< QSslCertificate > certs = uSource->peerCertificateChain();
	if (!certs.isEmpty()) {
		// Get the client's immediate SSL certificate
		const QSslCertificate &cert = certs.first();
		uSource->qslEmail           = cert.subjectAlternativeNames().values(QSsl::EmailEntry);
		uSource->qsHash             = QString::fromLatin1(cert.digest(QCryptographicHash::Sha1).toHex());
		if (!uSource->qslEmail.isEmpty() && uSource->bVerified) {
			QString subject;
			QString issuer;

			QStringList subjectList = cert.subjectInfo(QSslCertificate::CommonName);
			if (!subjectList.isEmpty()) {
				subject = subjectList.first();
			}

			QStringList issuerList = certs.first().issuerInfo(QSslCertificate::CommonName);
			if (!issuerList.isEmpty()) {
				issuer = issuerList.first();
			}

			log(uSource, QString::fromUtf8("Strong certificate for %1 <%2> (signed by %3)")
							 .arg(subject)
							 .arg(uSource->qslEmail.join(", "))
							 .arg(issuer));
		}

		for (const Ban &ban : m_bans) {
			if (ban.qsHash == uSource->qsHash) {
				log(uSource, QString("Certificate hash is banned: %1, Username: %2, Reason: %3.")
								 .arg(ban.qsHash, ban.qsUsername, ban.qsReason));
				uSource->rejectConnection();
			}
		}
	}
}

void Server::sslError(const QList< QSslError > &errors) {
	ServerUser *u = qobject_cast< ServerUser * >(sender());
	if (!u)
		return;

	bool ok = true;
	for (const QSslError &e : errors) {
		switch (e.error()) {
			case QSslError::InvalidPurpose:
				// Allow email certificates.
				break;
			case QSslError::NoPeerCertificate:
			case QSslError::SelfSignedCertificate:
			case QSslError::SelfSignedCertificateInChain:
			case QSslError::UnableToGetLocalIssuerCertificate:
			case QSslError::UnableToVerifyFirstCertificate:
			case QSslError::HostNameMismatch:
			case QSslError::CertificateNotYetValid:
			case QSslError::CertificateExpired:
				u->bVerified = false;
				break;
			default:
				log(u, QString("SSL Error: %1").arg(e.errorString()));
				ok = false;
		}
	}

	if (ok) {
		u->proceedAnyway();
	} else {
		// Due to a regression in Qt 5 (QTBUG-53906),
		// we can't 'force' disconnect (which calls
		// QAbstractSocket->abort()) when built against Qt 5.
		//
		// The bug is that Qt doesn't update the
		// QSslSocket's socket state when QSslSocket->abort()
		// is called.
		//
		// Our call to abort() happens when QSslSocket is inside
		// startHandshake(). That is, a handshake is in progress.
		//
		// After emitting the peerVerifyError/sslErrors signals,
		// startHandshake() checks whether the connection is still
		// in QAbstractSocket::ConectedState.
		//
		// Unfortunately, because abort() doesn't update the socket's
		// state to signal that it is no longer connected, startHandshake()
		// still thinks the socket is connected and will continue to
		// attempt to finish the handshake.
		//
		// Because abort() tears down a lot of internal state
		// of the QSslSocket, including the 'SSL *' object
		// associated with the socket, this is fatal and leads
		// to crashes, such as attempting to derefernce a nullptr
		// 'SSL *' object.
		//
		// To avoid this, we use a non-forceful disconnect
		// until this is fixed upstream.
		//
		// See
		// https://bugreports.qt.io/browse/QTBUG-53906
		// https://github.com/mumble-voip/mumble/issues/2334

		u->rejectConnection();
	}
}

void Server::connectionClosed(QAbstractSocket::SocketError err, const QString &reason) {
	if (reason.contains(QLatin1String("140E0197"))) {
		// A severe bug was introduced in qt/qtbase@93a803a6de27d9eb57931c431b5f3d074914f693.
		// q_SSL_shutdown() causes Qt to emit "error()" from unrelated QSslSocket(s), in addition to the correct
		// one. The issue causes this function to disconnect random authenticated clients.
		//
		// The workaround consists in ignoring a specific OpenSSL error:
		// "Error while reading: error:140E0197:SSL routines:SSL_shutdown:shutdown while in init [20]"
		//
		// Definitely not ideal, but it fixes a critical vulnerability.
		qWarning("Ignored OpenSSL error 140E0197 for %p", static_cast< void * >(sender()));
		return;
	}

	Connection *c = qobject_cast< Connection * >(sender());
	if (!c)
		return;
	if (c->bDisconnectedEmitted)
		return;
	c->bDisconnectedEmitted = true;

	ServerUser *u = static_cast< ServerUser * >(c);

	log(u, QString("Connection closed: %1 [%2]").arg(reason).arg(err));

	if (meta->assumedDBState == DBState::Normal && u->iId >= 0) {
		m_dbWrapper.updateLastDisconnect(iServerNum, static_cast< unsigned int >(u->iId));
	}

	if (u->was_authenticated) {
		if (m_channelListenerManager.isListeningToAny(u->uiSession)) {
			for (unsigned int channelID : m_channelListenerManager.getListenedChannelsForUser(u->uiSession)) {
				// Remove the client from the list on the server
				m_channelListenerManager.removeListener(u->uiSession, channelID);
			}
		}

		m_channelListenerManager.removeVolumeAdjustmentsOfUser(u->uiSession);

		MumbleProto::UserRemove mpur;
		mpur.set_session(u->uiSession);
		sendExcept(u, mpur);

		if (u->m_clientType == ClientType::BOT) {
			m_botCount--;
		}

		emit userDisconnected(u);
	}

	Channel *old = u->cChannel;

	{
		QWriteLocker wl(&qrwlVoiceThread);

		qhUsers.remove(u->uiSession);
		// The UDP relay reads the router while holding the voice-thread read lock.
		m_videoRouter.removeUser(u->uiSession);
		m_pendingConnections.erase(u);
		removeHostUser(u);

		quint16 port = (u->saiUdpAddress.ss_family == AF_INET6)
						   ? (reinterpret_cast< sockaddr_in6 * >(&u->saiUdpAddress)->sin6_port)
						   : (reinterpret_cast< sockaddr_in * >(&u->saiUdpAddress)->sin_port);
		const QPair< HostAddress, quint16 > &key = QPair< HostAddress, quint16 >(u->haAddress, port);
		qhPeerUsers.remove(key);

		if (old)
			old->removeUser(u);

		// Drop their stream announcements (the router dropped their streams and subscriptions above). Sessions
		// are recycled from qqIds below, so leaving stale entries behind would attach them to whoever inherits
		// the number next. Under this lock: the UDP thread looks streams up in this map for every video
		// datagram it relays (videoStreamCarriesAudio), holding the read lock, and a std::map changed while
		// another thread reads it can crash the server.
		for (auto it = m_videoAnnouncements.begin(); it != m_videoAnnouncements.end();) {
			it = it->first.first == u->uiSession ? m_videoAnnouncements.erase(it) : std::next(it);
		}

		for (ServerUser *user : qhUsers) {
			for (WhisperTarget &target : user->qmTargets) {
				std::erase(target.sessions, u->uiSession);
			}
		}
	}

	if (old && old->bTemporary && old->qlUsers.isEmpty()) {
		auto func_ptr = std::mem_fn(&Server::removeTemporaryChannelIfEmpty);
		QCoreApplication::instance()->postEvent(this, new ExecEvent(std::bind(func_ptr, this, old->iId)));
	}

	if (u->uiSession > 0 && u->uiSession < iMaxUsers * 2)
		qqIds.enqueue(u->uiSession); // Reinsert session id into pool

	if (u->was_authenticated) {
		clearTempGroups(u);     // Also clears ACL cache
		recheckCodecVersions(); // Maybe can choose a better codec now
	}

	u->deleteLater();

	if (qhUsers.isEmpty())
		stopThread();
}

void Server::message(Mumble::Protocol::TCPMessageType type, const QByteArray &qbaMsg, ServerUser *u) {
	ZoneScopedN(TracyConstants::TCP_PACKET_PROCESSING_ZONE);

	if (!u) {
		u = static_cast< ServerUser * >(sender());
	}

	switch (u->sState) {
		case ServerUser::Rejected:
			// Discard message
			return;
		case ServerUser::Connected:
		case ServerUser::Authenticating:
			break;
		case ServerUser::Authenticated:
			u->resetActivityTime();
			break;
	}

	if (type == Mumble::Protocol::TCPMessageType::UDPTunnel) {
		const auto len = qbaMsg.size();
		if (len < 2 || static_cast< std::size_t >(len) > Mumble::Protocol::MAX_UDP_PACKET_SIZE) {
			// Drop messages that are too small to be senseful or that are bigger than allowed
			return;
		}

		QReadLocker rl(&qrwlVoiceThread);

		u->aiUdpFlag = 0;

		m_tcpTunnelDecoder.setProtocolVersion(u->m_version);

		if (m_tcpTunnelDecoder.decode(std::span< const Mumble::Protocol::byte >(
				reinterpret_cast< const Mumble::Protocol::byte * >(qbaMsg.constData()),
				static_cast< std::size_t >(qbaMsg.size())))) {
			// Note: only audio is handled here. Video is never tunnelled over TCP - a client that has fallen
			// back to the tunnel stops sending it, and relayVideo() skips recipients without a UDP path - so
			// anything else arriving in a UDPTunnel message is dropped.
			if (m_tcpTunnelDecoder.getMessageType() == Mumble::Protocol::UDPMessageType::Audio) {
				Mumble::Protocol::AudioData audioData = m_tcpTunnelDecoder.getAudioData();
				// Allow all voice packets through by default.
				bool ok = true;
				// ...Unless we're in Opus mode. In Opus mode, only Opus packets are allowed.
				if (bOpus && audioData.usedCodec != Mumble::Protocol::AudioCodec::Opus) {
					ok = false;
				}

				if (ok) {
					// Add session id
					audioData.senderSession = u->uiSession;

					processMsg(u, std::move(audioData), m_tcpAudioReceivers, m_tcpAudioEncoder);
				}
			}
		}

		return;
	}

	if (meta->assumedDBState == DBState::ReadOnly) {
		// This serves as a filter block to discard all messages that can cause any writes/changes to
		// the underlying database.
		// This is intentionally somewhat coarse, leaning on the side of dropping messages that due to
		// their specific contents wouldn't actually cause a DB change, in order to make it more likely
		// for the filtering to remain the same-ish even if the exact handling for a given message type
		// (slightly) changes.
		// The overall idea is to only allow messages through that are required for still being able to
		// allow people on the server to keep switching channels and talking to each other.
		switch (type) {
			// The essentials
			case Mumble::Protocol::TCPMessageType::Ping:
			case Mumble::Protocol::TCPMessageType::TextMessage:
			case Mumble::Protocol::TCPMessageType::CryptSetup:
			case Mumble::Protocol::TCPMessageType::VoiceTarget:
			case Mumble::Protocol::TCPMessageType::PluginDataTransmission:

			// Note: VideoState and VideoSubscribe are deliberately absent. Video relaying should not need
			// the database, so they will belong here eventually, but adding them now would allowlist a
			// property of an implementation that does not exist yet and that nothing would re-check once
			// it is written. FileTransfer will never belong here: it writes file metadata to the database.

			// These are also possible, but not strictly required
			case Mumble::Protocol::TCPMessageType::QueryUsers:
			case Mumble::Protocol::TCPMessageType::Version:
			case Mumble::Protocol::TCPMessageType::PermissionQuery:
			case Mumble::Protocol::TCPMessageType::UserStats:
			case Mumble::Protocol::TCPMessageType::RequestBlob:
				break;
			// In case the user is authenticated as a registered user, a DB update can occur, which is
			// why we have to block connections from new clients in read-only mode.
			case Mumble::Protocol::TCPMessageType::Authenticate: {
				MumbleProto::Reject mpr;
				mpr.set_reason("The server is currently in read-only mode and doesn't accept new connections");
				mpr.set_type(MumbleProto::Reject_RejectType_NoNewConnections);
				sendMessage(u, mpr);
				u->rejectConnection();
			}
				[[fallthrough]];
			default:
				// TODO: Notify the user that a package has been dropped due to read-only mode
				log(u, QString::fromLatin1("Dropping TCP message of type %1 in read-only mode")
						   .arg(QString::fromStdString(messageTypeName(type))));
				return;
		}
	}

#ifdef QT_NO_DEBUG
#	define PROCESS_MUMBLE_TCP_MESSAGE(name, value)                                          \
		case Mumble::Protocol::TCPMessageType::name: {                                       \
			MumbleProto::name msg;                                                           \
			if (msg.ParseFromArray(qbaMsg.constData(), static_cast< int >(qbaMsg.size()))) { \
				msg.DiscardUnknownFields();                                                  \
				msg##name(u, msg);                                                           \
			}                                                                                \
			break;                                                                           \
		}
#else
#	define PROCESS_MUMBLE_TCP_MESSAGE(name, value)                                          \
		case Mumble::Protocol::TCPMessageType::name: {                                       \
			MumbleProto::name msg;                                                           \
			if (msg.ParseFromArray(qbaMsg.constData(), static_cast< int >(qbaMsg.size()))) { \
				if (type != Mumble::Protocol::TCPMessageType::Ping) {                        \
					printf("== %s:\n", #name);                                               \
					msg.PrintDebugString();                                                  \
				}                                                                            \
				msg.DiscardUnknownFields();                                                  \
				msg##name(u, msg);                                                           \
			}                                                                                \
			break;                                                                           \
		}
#endif

	switch (type) { MUMBLE_ALL_TCP_MESSAGES }

#undef PROCESS_MUMBLE_TCP_MESSAGE
}

void Server::checkTimeout() {
	QList< ServerUser * > qlClose;

	qrwlVoiceThread.lockForRead();
	for (ServerUser *u : qhUsers) {
		if (u->activityTime() > (iTimeout * 1000)) {
			log(u, "Timeout");
			qlClose.append(u);
		}
	}
	qrwlVoiceThread.unlock();
	for (ServerUser *u : qlClose) {
		u->rejectConnection(true);
	}

	endStaleVideoStreams();
}

void Server::checkHandshakeTimeout() {
	const std::int64_t deadline = std::chrono::duration_cast< std::chrono::milliseconds >(handshakeTimeout).count();

	// Collect first and reject afterwards: rejectConnection() can synchronously trigger
	// connectionClosed(), which erases from m_pendingConnections and would otherwise invalidate
	// the iterator we are looping over.
	std::vector< ServerUser * > toClose;
	for (ServerUser *u : m_pendingConnections) {
		if (u->sState != ServerUser::Authenticated && u->activityTime() > deadline) {
			log(u, "Handshake timeout");
			toClose.push_back(u);
		}
	}

	for (ServerUser *u : toClose) {
		u->rejectConnection(true);
	}

	if (m_pendingConnections.empty()) {
		m_handshakeTimeoutTimer.stop();
	}
}

void Server::tcpTransmitData(QByteArray a, unsigned int id) {
	Connection *c = qhUsers.value(id);
	if (c) {
		QByteArray qba;
		const auto len = a.size();

		qba.resize(len + 6);
		unsigned char *uc = reinterpret_cast< unsigned char * >(qba.data());
		*reinterpret_cast< quint16 * >(&uc[0]) =
			qToBigEndian(static_cast< quint16 >(Mumble::Protocol::TCPMessageType::UDPTunnel));
		*reinterpret_cast< quint32 * >(&uc[2]) = qToBigEndian(static_cast< quint32 >(len));
		memcpy(uc + 6, a.constData(), static_cast< std::size_t >(len));

		c->sendMessage(qba);
		c->forceFlush();
	}
}

void Server::doSync(unsigned int id) {
	ServerUser *u = qhUsers.value(id);
	if (u) {
		log(u, "Requesting crypt-nonce resync");
		MumbleProto::CryptSetup mpcs;
		sendMessage(u, mpcs);
	}
}

void Server::sendProtoMessage(ServerUser *u, const ::google::protobuf::Message &msg,
							  Mumble::Protocol::TCPMessageType msgType) {
	QByteArray cache;
	u->sendMessage(msg, msgType, cache);
}

void Server::sendProtoAll(const ::google::protobuf::Message &msg, Mumble::Protocol::TCPMessageType msgType,
						  Version::full_t version, Version::CompareMode mode) {
	sendProtoExcept(nullptr, msg, msgType, version, mode);
}

void Server::sendProtoExcept(ServerUser *u, const ::google::protobuf::Message &msg,
							 Mumble::Protocol::TCPMessageType msgType, Version::full_t version,
							 Version::CompareMode mode) {
	QByteArray cache;
	for (ServerUser *usr : qhUsers) {
		if ((usr != u) && (usr->sState == ServerUser::Authenticated)) {
			assert(mode == Version::CompareMode::AtLeast || mode == Version::CompareMode::LessThan);

			const bool isUnknown = version == Version::UNKNOWN;
			const bool fulfillsVersionRequirement =
				mode == Version::CompareMode::AtLeast ? usr->m_version >= version : usr->m_version < version;
			if (isUnknown || fulfillsVersionRequirement) {
				usr->sendMessage(msg, msgType, cache);
			}
		}
	}
}

void Server::removeHostUser(ServerUser *u) {
	auto it = qhHostUsers.find(u->haAddress);
	if (it != qhHostUsers.end()) {
		it->remove(u);
		if (it->isEmpty()) {
			qhHostUsers.erase(it);
		}
	}
}

void Server::removeTemporaryChannelIfEmpty(unsigned int id) {
	// The removal is deferred, so the channel might have been refilled or replaced by a different one in the meantime
	Channel *c = qhChannels.value(id);
	if (c && c->bTemporary && c->qlUsers.isEmpty())
		removeChannel(c);
}

void Server::removeChannel(Channel *chan, Channel *dest) {
	if (!dest)
		dest = chan->cParent;

	{
		QWriteLocker wl(&qrwlVoiceThread);
		chan->unlink(nullptr);
	}

	// Note: we use a copy of qlChannels in order to avoid (indirect) concurrent modification of the list while we are
	// iterating over it.
	for (Channel *c : QList< Channel * >(chan->qlChannels)) {
		removeChannel(c, dest);
	}

	// Note: we use a copy of qlUsers in order to avoid (indirect) concurrent modification of the list while we are
	// iterating over it.
	for (User *p : QList< User * >(chan->qlUsers)) {
		{
			QWriteLocker wl(&qrwlVoiceThread);
			chan->removeUser(p);
		}

		Channel *target = dest;
		while (target->cParent
			   && (!hasPermission(static_cast< ServerUser * >(p), target, ChanACL::Enter)
				   || isChannelFull(target, static_cast< ServerUser * >(p))))
			target = target->cParent;

		MumbleProto::UserState mpus;
		mpus.set_session(p->uiSession);
		mpus.set_channel_id(target->iId);
		userEnterChannel(p, target, mpus);
		sendAll(mpus);
		emit userStateChanged(p);
	}

	for (unsigned int userSession : m_channelListenerManager.getListenersForChannel(chan->iId)) {
		const ServerUser *user = qhUsers.value(userSession);
		if (!user) {
			continue;
		}

		deleteChannelListener(*user, *chan);

		// Notify that all clients that have been listening to this channel, will do so no more
		MumbleProto::UserState mpus;
		mpus.set_session(user->uiSession);
		mpus.add_listening_channel_remove(chan->iId);

		sendAll(mpus);
	}

	m_channelListenerManager.removeVolumeAdjustmentsOfChannel(chan->iId);

	MumbleProto::ChannelRemove mpcr;
	mpcr.set_channel_id(chan->iId);
	sendAll(mpcr);

	if (!chan->bTemporary) {
		m_dbWrapper.deleteChannel(iServerNum, static_cast< unsigned int >(chan->iId));
	}

	emit channelRemoved(chan);

	{
		QWriteLocker wl(&qrwlVoiceThread);

		if (chan->cParent) {
			chan->cParent->removeChannel(chan);
		}

		qhChannels.remove(chan->iId);

		for (ServerUser *user : qhUsers) {
			for (auto it = user->qmTargets.begin(); it != user->qmTargets.end(); ++it) {
				if (std::erase_if(it->channels,
								  [chan](const WhisperTarget::Channel &target) { return target.id == chan->iId; })
					> 0) {
					user->qmTargetCache.remove(it.key());
				}
			}
		}
	}

	{
		QMutexLocker qml(&qmCache);

		for (ChanACL::ChanCache *cache : acCache) {
			cache->remove(chan);
		}
	}

	delete chan;
}

bool Server::unregisterUser(int id) {
	if (id < 0 || getRegisteredUserName(id).isEmpty()) {
		return false;
	}

	QMap< int, QString > details = m_dbWrapper.getRegisteredUserDetails(iServerNum, static_cast< unsigned int >(id));

	assert(details.contains(static_cast< int >(::mumble::server::db::UserProperty::Name)));
	qhUserIDCache.remove(details.value(static_cast< int >(::mumble::server::db::UserProperty::Name)));
	qhUserNameCache.remove(id);

	int res = -2;
	emit unregisterUserSig(res, id);
	m_dbWrapper.unregisterUser(iServerNum, static_cast< unsigned int >(id));


	{
		QMutexLocker lock(&qmCache);

		for (Channel *c : qhChannels) {
			bool write            = false;
			QList< ChanACL * > ql = c->qlACL;

			for (ChanACL *acl : ql) {
				if (acl->iUserId == id) {
					c->qlACL.removeAll(acl);
					write = true;
				}
			}
			for (Group *g : c->qhGroups) {
				bool addrem = g->qsAdd.remove(id);
				bool remrem = g->qsRemove.remove(id);
				write       = write || addrem || remrem;
			}
			if (write && !c->bTemporary) {
				m_dbWrapper.updateChannelData(iServerNum, *c);
			}
		}
	}

	for (ServerUser *u : qhUsers) {
		if (u->iId == id) {
			clearACLCache(u);
			MumbleProto::UserState mpus;
			mpus.set_session(u->uiSession);
			// NOTE: We are assuming that the integer representation on the receiving end's machine is the same as on
			// our machine in order to guarantee that back-casting the unsigned ID to a signed one will give back the
			// value of -1. This is not ideal, but given it has seemingly worked for this long, it is not likely to
			// start breaking now.
			mpus.set_user_id(static_cast< unsigned int >(-1));
			sendAll(mpus);

			u->iId = -1;
			break;
		}
	}

	return true;
}

void Server::userEnterChannel(User *p, Channel *c, MumbleProto::UserState &mpus) {
	if (p->cChannel == c)
		return;

	Channel *old = p->cChannel;

	// Who could see what before the move, for syncVideoVisibility() at the end to diff against.
	const VideoVisibility videoBefore = videoVisibilityFor(static_cast< ServerUser * >(p));

	{
		QWriteLocker wl(&qrwlVoiceThread);
		c->addUser(p);

		bool mayspeak = ChanACL::hasPermission(static_cast< ServerUser * >(p), c, ChanACL::Speak, nullptr);
		bool sup      = p->bSuppress;

		if (mayspeak == sup) {
			// Ok, he can speak and was suppressed, or vice versa
			p->bSuppress = !mayspeak;
			mpus.set_suppress(p->bSuppress);
		}

		if (p->bPrioritySpeaker) {
			// Clear priority speaker flag when switching channels
			p->bPrioritySpeaker = false;
			mpus.set_priority_speaker(p->bPrioritySpeaker);
		}
	}

	clearACLCache(p);

	if (p->iId >= 0 && !p->cChannel->bTemporary) {
		m_dbWrapper.setLastChannel(iServerNum, *static_cast< ServerUser * >(p));
	}

	if (old && old->bTemporary && old->qlUsers.isEmpty()) {
		auto func_ptr = std::mem_fn(&Server::removeTemporaryChannelIfEmpty);
		QCoreApplication::instance()->postEvent(this, new ExecEvent(std::bind(func_ptr, this, old->iId)));
	}

	sendClientPermission(static_cast< ServerUser * >(p), c);
	if (c->cParent)
		sendClientPermission(static_cast< ServerUser * >(p), c->cParent);

	// Moving into a channel where somebody is already sharing is the same problem as connecting into
	// one: the announcement happened before this user could receive it, so it has to be repeated. The
	// reverse cases - the mover is the one sharing, or is leaving a stream behind - are the same problem
	// seen from the other side, and were not handled at all before this went through a proper diff.
	syncVideoVisibility(static_cast< ServerUser * >(p), videoBefore);
}

bool Server::hasPermission(ServerUser *p, Channel *c, QFlags< ChanACL::Perm > perm) {
	QMutexLocker qml(&qmCache);
	return ChanACL::hasPermission(p, c, perm, &acCache);
}

QFlags< ChanACL::Perm > Server::effectivePermissions(ServerUser *p, Channel *c) {
	QMutexLocker qml(&qmCache);
	return ChanACL::effectivePermissions(p, c, &acCache);
}

void Server::sendClientPermission(ServerUser *u, Channel *c, bool explicitlyRequested) {
	unsigned int perm;

	if (u->iId == 0)
		return;

	{
		QMutexLocker qml(&qmCache);
		// Abuse that hasPermission will update acCache with the latest permissions (all of them,
		// not only the requested one) so that we can pull this information out of it afterwards.
		ChanACL::hasPermission(u, c, ChanACL::Enter, &acCache);
		perm = acCache.value(u)->value(c);
	}

	if (explicitlyRequested) {
		// Store the last channel the client showed explicit interest in
		u->iLastPermissionCheck = static_cast< int >(c->iId);
	}

	if (explicitlyRequested || u->qmPermissionSent.value(static_cast< int >(c->iId)) != perm) {
		// Send the permission info only if the client has explicitly asked for it
		// or if the permissions have changed since the last time the client has
		// been informed about permission for this channel.
		u->qmPermissionSent.insert(static_cast< int >(c->iId), perm);

		MumbleProto::PermissionQuery mppq;
		mppq.set_channel_id(c->iId);
		mppq.set_permissions(perm);

		sendMessage(u, mppq);
	}
}

/* This function is a helper for clearACLCache and assumes qmCache is held.
 * First, check if anything actually changed, or if the list is getting awfully large,
 * because this function is potentially quite expensive.
 * If all the items are still valid; great. If they aren't, send off the last channel
 * the client expliticly asked for -- this may not be what it wants, but it's our best
 * guess.
 */

void Server::flushClientPermissionCache(ServerUser *u, MumbleProto::PermissionQuery &mppq) {
	bool match = (u->qmPermissionSent.count() < 20);
	for (auto i = u->qmPermissionSent.constBegin(); (match && (i != u->qmPermissionSent.constEnd())); ++i) {
		Channel *c = qhChannels.value(static_cast< unsigned int >(i.key()));
		if (!c) {
			match = false;
		} else {
			ChanACL::hasPermission(u, c, ChanACL::Enter, &acCache);
			unsigned int perm = acCache.value(u)->value(c);
			if (perm != i.value())
				match = false;
		}
	}

	if (match)
		return;

	u->qmPermissionSent.clear();

	Channel *c = qhChannels.value(static_cast< unsigned int >(u->iLastPermissionCheck));
	if (!c) {
		c                       = u->cChannel;
		u->iLastPermissionCheck = static_cast< int >(c->iId);
	}

	ChanACL::hasPermission(u, c, ChanACL::Enter, &acCache);
	unsigned int perm = acCache.value(u)->value(c);
	u->qmPermissionSent.insert(static_cast< int >(c->iId), perm);

	mppq.Clear();
	mppq.set_channel_id(c->iId);
	mppq.set_permissions(perm);
	mppq.set_flush(true);

	sendMessage(u, mppq);
}

void Server::sendActiveVideoStreams(ServerUser *user) {
	// mayReceiveVideo() below would refuse every stream to a client that does not speak video anyway; this
	// just says so up front.
	if (!user || user->sState != ServerUser::Authenticated || !user->m_videoCapable) {
		return;
	}

	for (const auto &entry : m_videoAnnouncements) {
		const unsigned int sender = entry.first.first;

		// Never announce a stream to somebody who could not subscribe to it: doing so would tell them
		// that the sender is sharing and offer them a subscription that can only be refused.
		if (sender == user->uiSession || !mayReceiveVideo(user->uiSession, sender)) {
			continue;
		}

		sendMessage(user, entry.second);
	}
}

void Server::revalidateVideoSubscriptions() {
	QWriteLocker videoLock(&qrwlVoiceThread);

	std::vector< VideoRouter::StreamKey > ended;
	for (const VideoRouter::DroppedSubscription &dropped : m_videoRouter.revalidate(&ended)) {
		ServerUser *subscriber = qhUsers.value(dropped.subscriber);

		if (!subscriber || subscriber->sState != ServerUser::Authenticated) {
			continue;
		}

		MumbleProto::VideoSubscribe mpvs;
		mpvs.set_session(dropped.sender);
		mpvs.set_stream_id(dropped.streamID);
		mpvs.set_subscribe(false);

		sendMessage(subscriber, mpvs);
	}

	// A stream the router ended because its sender may no longer share is over for everyone, as if the
	// sender had ended it. Its announcement used to stay behind: replayed to everyone who connected or
	// changed channel later, and left out of MAX_STREAMS_PER_SENDER, which counts the router's streams, so
	// each loss of the right to share made room for that many more announcements beside the old ones.
	for (const VideoRouter::StreamKey &key : ended) {
		forgetVideoStream(key.sender, key.streamID);
	}
}

void Server::renewMediaKeys(unsigned int session) {
	ServerUser *user = qhUsers.value(session);

	if (!user || user->sState != ServerUser::Authenticated) {
		return;
	}

	{
		QMutexLocker l(&user->qmCrypt);

		user->m_mediaKeyRenewalPending = false;

		// Checked again: by now the session may belong to someone who connected since, with a sequence of their
		// own that is nowhere near the end.
		if (user->videoCrypt.isValid() && user->videoCrypt.nextSequence() < iVideoRekeySequence) {
			return;
		}

		// As at connection time (msgAuthenticate). Datagrams already on their way under the old keys, in either
		// direction, fail to decrypt and are lost - a moment's gap, once in billions of datagrams.
		user->csCrypt->genKey();

		if (!user->videoCrypt.deriveFromSessionKey(user->csCrypt->getRawKey(), true)) {
			log(user, "Could not derive the video key from the renewed session key; video will not work for this "
					  "user");
		}

		MumbleProto::CryptSetup mpcrypt;
		mpcrypt.set_key(user->csCrypt->getRawKey());
		mpcrypt.set_server_nonce(user->csCrypt->getEncryptIV());
		mpcrypt.set_client_nonce(user->csCrypt->getDecryptIV());
		sendMessage(user, mpcrypt);
	}

	log(user, "Renewed the encryption keys before the video sequence ran out");
}

void Server::forgetVideoStream(unsigned int senderSession, unsigned int streamID) {
	m_videoAnnouncements.erase(std::make_pair(senderSession, streamID));

	// Drop the stream's bandwidth meter with it, as msgVideoState's own active=false handling does.
	if (ServerUser *sender = qhUsers.value(senderSession)) {
		sender->m_videoStreamBandwidth.erase(streamID);
	}

	// Ends the stream for everyone who could see it, exactly as msgVideoState's own active=false handling
	// would - not only current subscribers, matching the class comment on VideoRouter about re-checking
	// permission on every delivery rather than trusting a subscription that was correct a minute ago.
	MumbleProto::VideoState end;
	end.set_session(senderSession);
	end.set_stream_id(streamID);
	end.set_active(false);

	for (ServerUser *user : qhUsers) {
		if (user->uiSession == senderSession || user->sState != ServerUser::Authenticated) {
			continue;
		}

		if (mayReceiveVideo(user->uiSession, senderSession)) {
			sendMessage(user, end);
		}
	}
}

void Server::endStaleVideoStreams() {
	QWriteLocker videoLock(&qrwlVoiceThread);
	// 30 seconds, matching this server's own default connection timeout (iTimeout): the same order of
	// magnitude a client is already willing to wait before giving up on the connection itself, applied to
	// one stream on it instead of the whole thing. Generous enough that a genuinely alive, entirely
	// static screen share still produces some traffic well inside this window at any ordinary framerate
	// (see the client's own periodic per-tile refresh, VideoEncoder.h), so the real risk being guarded
	// against is a false end of a legitimately quiet stream, not a slow reaction to a dead one.
	constexpr std::int64_t STALE_VIDEO_TIMEOUT_MSEC = 30000;

	const std::int64_t now = tUptime.elapsed< std::chrono::milliseconds >().count();

	for (const VideoRouter::StreamKey &key : m_videoRouter.staleStreams(now, STALE_VIDEO_TIMEOUT_MSEC)) {
		// The userless overload, deliberately: staleStreams() reporting a sender at all already implies
		// VideoRouter still holds live state for them, but qhUsers is this class's own bookkeeping, not
		// something to assume is in lockstep with it - log(ServerUser*, ...) dereferences unconditionally,
		// and a null sender here should be a log line, not a crash.
		log(QString("Video stream %1/%2 went silent with an active subscriber and was ended")
				.arg(key.sender)
				.arg(key.streamID));

		m_videoRouter.announceStream(key.sender, key.streamID, false);
		forgetVideoStream(key.sender, key.streamID);
	}
}

void Server::clearACLCache(User *p) {
	MumbleProto::PermissionQuery mppq;

	{
		QMutexLocker qml(&qmCache);

		if (p) {
			ChanACL::ChanCache *h = acCache.take(p);
			delete h;

			flushClientPermissionCache(static_cast< ServerUser * >(p), mppq);
		} else {
			for (ChanACL::ChanCache *h : acCache) {
				delete h;
			}
			acCache.clear();

			for (ServerUser *u : qhUsers) {
				if (u->sState == ServerUser::Authenticated) {
					flushClientPermissionCache(u, mppq);
				}
			}
		}

		// A change in ACLs could also change a user's suppression state
		MumbleProto::UserState mpus;
		auto processingFunction = [&](ServerUser *user) {
			bool maySpeak = ChanACL::hasPermission(user, user->cChannel, ChanACL::Speak, &acCache);

			if (maySpeak == user->bSuppress) {
				// Mirror a user's ability to speak in the current channel (by means of the ACLs) in the suppress
				// property (not being allowed to speak -> suppressed and vice versa)
				user->bSuppress = !maySpeak;

				mpus.Clear();
				mpus.set_session(user->uiSession);
				mpus.set_suppress(user->bSuppress);
				sendAll(mpus);
			}
		};

		if (p) {
			processingFunction(static_cast< ServerUser * >(p));
		} else {
			for (ServerUser *currentUser : qhUsers) {
				processingFunction(currentUser);
			}
		}
	}

	// Use fresh ACL results and release qmCache before acquiring the voice-thread lock.
	revalidateVideoSubscriptions();

	// A change in ACLs means that the user might be able to whisper
	// to users it didn't have permission to do before (or vice versa)
	clearWhisperTargetCache();
}

void Server::clearWhisperTargetCache() {
	QWriteLocker lock(&qrwlVoiceThread);

	for (ServerUser *u : qhUsers) {
		u->qmTargetCache.clear();
	}
}

QString Server::addressToString(const QHostAddress &adr, unsigned short port) {
	HostAddress ha(adr);

	if ((Meta::mp->iObfuscate != 0)) {
		QCryptographicHash h(QCryptographicHash::Sha1);
		QByteArrayView byteView(reinterpret_cast< const char * >(&Meta::mp->iObfuscate), sizeof(Meta::mp->iObfuscate));
#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
		h.addData(byteView);
#else
		h.addData(reinterpret_cast< const char * >(&Meta::mp->iObfuscate), sizeof(Meta::mp->iObfuscate));
#endif
		if (adr.protocol() == QAbstractSocket::IPv4Protocol) {
			quint32 num = adr.toIPv4Address();
			byteView    = { reinterpret_cast< const char * >(&num), sizeof(num) };
#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
			h.addData(byteView);
#else
			h.addData(reinterpret_cast< const char * >(&num), sizeof(num));
#endif
		} else if (adr.protocol() == QAbstractSocket::IPv6Protocol) {
			Q_IPV6ADDR num = adr.toIPv6Address();
			byteView       = { reinterpret_cast< const char * >(num.c), sizeof(num.c) };
#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
			h.addData(byteView);
#else
			h.addData(reinterpret_cast< const char * >(num.c), sizeof(num.c));
#endif
		}
		return QString("<<%1:%2>>").arg(QString::fromLatin1(h.result().toHex()), QString::number(port));
	}
	return QString("%1:%2").arg(ha.toString(), QString::number(port));
}

bool Server::validateUserName(const QString &name) {
	// We expect the name passed to this function to be fully trimmed already. This way we
	// prevent "empty" names (at least with the default username restriction).
	if (name.length() > 512 || name.length() != name.trimmed().length()) {
		return false;
	}

	qrUserName.setPatternOptions(QRegularExpression::UseUnicodePropertiesOption);

	return qrUserName.match(name).hasMatch();
}

bool Server::validateChannelName(const QString &name) {
	if (name.length() > 512) {
		return false;
	}

	qrChannelName.setPatternOptions(QRegularExpression::UseUnicodePropertiesOption);

	return qrChannelName.match(name).hasMatch();
}

bool Server::validateGroupACL(const QString &group, const QSet< QString > &allgroups) {
	::mumble::server::db::LegacyGroupData groupData =
		::mumble::server::db::parseLegacyGroupSpecification(group.toStdString());

	if (groupData.isAccessToken) {
		return true;
	}

	if (groupData.isCertHash) {
		return true;
	}

	if (::mumble::server::db::parseMetaGroup(groupData.name)) {
		return true;
	}

	return allgroups.contains(QString::fromStdString(groupData.name));
}

void Server::recheckCodecVersions(ServerUser *connectingUser) {
	QMap< int, int > qmCodecUsercount;
	QMap< int, int >::const_iterator i;
	int users = 0;
	int opus  = 0;

	// Count how many users use which codec
	for (ServerUser *u : qhUsers) {
		if (u->qlCodecs.isEmpty() && !u->bOpus)
			continue;

		++users;
		if (u->bOpus)
			++opus;

		for (int version : u->qlCodecs)
			++qmCodecUsercount[version];
	}

	if (!users)
		return;

	// Enable Opus if the number of users with Opus is higher than the threshold
	bool enableOpus = ((opus * 100 / users) >= iOpusThreshold);

	// Find the best possible codec most users support
	int version       = 0;
	int maximum_users = 0;
	i                 = qmCodecUsercount.constEnd();
	do {
		--i;
		if (i.value() > maximum_users) {
			version       = i.key();
			maximum_users = i.value();
		}
	} while (i != qmCodecUsercount.constBegin());

	int current_version = bPreferAlpha ? iCodecAlpha : iCodecBeta;

	// If we don't already use the compat bitstream version set
	// it as alpha and announce it. If another codec now got the
	// majority set it as the opposite of the currently valid bPreferAlpha
	// and announce it.

	if (current_version != version) {
		if (version == static_cast< qint32 >(0x8000000b))
			bPreferAlpha = true;
		else
			bPreferAlpha = !bPreferAlpha;

		if (bPreferAlpha)
			iCodecAlpha = version;
		else
			iCodecBeta = version;
	} else if (bOpus == enableOpus) {
		if (bOpus && connectingUser && !connectingUser->bOpus) {
			sendTextMessage(
				nullptr, connectingUser, false,
				QLatin1String(
					"<strong>WARNING:</strong> Your client doesn't support the Opus codec the server is using, you "
					"won't be able to talk or hear anyone. Please upgrade to a client with Opus support."));
		}
		return;
	}

	bOpus = enableOpus;

	MumbleProto::CodecVersion mpcv;
	mpcv.set_alpha(iCodecAlpha);
	mpcv.set_beta(iCodecBeta);
	mpcv.set_prefer_alpha(bPreferAlpha);
	mpcv.set_opus(bOpus);
	sendAll(mpcv);

	if (bOpus) {
		for (ServerUser *u : qhUsers) {
			// Prevent connected users that could not yet declare their opus capability during msgAuthenticate from
			// being spammed. Only authenticated users and the currently connecting user (if recheck is called in
			// that context) have a reliable u->bOpus.
			if ((u->sState == ServerUser::Authenticated || u == connectingUser) && !u->bOpus) {
				sendTextMessage(nullptr, u, false,
								QLatin1String("<strong>WARNING:</strong> Your client doesn't support the Opus "
											  "codec the server is switching "
											  "to, you won't be able to talk or hear anyone. Please upgrade to a "
											  "client with Opus support."));
			}
		}
	}

	log(QString::fromLatin1("CELT codec switch %1 %2 (prefer %3) (Opus %4)")
			.arg(iCodecAlpha, 0, 16)
			.arg(iCodecBeta, 0, 16)
			.arg(bPreferAlpha ? iCodecAlpha : iCodecBeta, 0, 16)
			.arg(bOpus));
}

void Server::hashAssign(QString &dest, QByteArray &hash, const QString &src) {
	dest = src;
	if (src.length() >= 128)
		hash = sha1(src);
	else
		hash = QByteArray();
}

void Server::hashAssign(QByteArray &dest, QByteArray &hash, const QByteArray &src) {
	dest = src;
	if (src.length() >= 128)
		hash = sha1(src);
	else
		hash = QByteArray();
}

bool Server::isTextAllowed(QString &text, bool &changed) {
	changed = false;

	if (!bAllowHTML) {
		QString out;
		if (HTMLFilter::filter(text, out)) {
			changed = true;
			text    = out;
		}
		return ((iMaxTextMessageLength == 0) || (text.length() <= iMaxTextMessageLength));
	} else {
		auto length = text.length();

		// No limits
		if ((iMaxTextMessageLength == 0) && (iMaxImageMessageLength == 0))
			return true;

		// Over Image limit? (If so, always fail)
		if ((iMaxImageMessageLength != 0) && (length > iMaxImageMessageLength))
			return false;

		// Under textlength?
		if ((iMaxTextMessageLength == 0) || (length <= iMaxTextMessageLength))
			return true;

		// Over textlength, under imagelength. If no XML, this is a fail.
		if (!text.contains(QLatin1Char('<')))
			return false;

		// Strip value from <img>s src attributes to check text-length only -
		// we already ensured the img-length requirement is met
		QString qsOut;
		QXmlStreamReader qxsr(QString::fromLatin1("<document>%1</document>").arg(text));
		QXmlStreamWriter qxsw(&qsOut);
		while (!qxsr.atEnd()) {
			switch (qxsr.readNext()) {
				case QXmlStreamReader::Invalid:
					return false;
				case QXmlStreamReader::StartElement: {
					if (qxsr.name() == QLatin1String("img")) {
						qxsw.writeStartElement(qxsr.namespaceUri().toString(), qxsr.name().toString());
						for (const QXmlStreamAttribute &a : qxsr.attributes()) {
							if (a.name() != QLatin1String("src")) {
								qxsw.writeAttribute(a);
							}
						}
					} else {
						qxsw.writeCurrentToken(qxsr);
					}
				} break;
				default:
					qxsw.writeCurrentToken(qxsr);
					break;
			}
		}

		length = qsOut.length();

		return (length <= iMaxTextMessageLength);
	}
}

bool Server::isChannelFull(Channel *c, ServerUser *u) {
	if (u && hasPermission(u, c, ChanACL::Write)) {
		return false;
	}
	if (c->uiMaxUsers) {
		return static_cast< unsigned int >(c->qlUsers.count()) >= c->uiMaxUsers;
	}
	if (iMaxUsersPerChannel) {
		return static_cast< unsigned int >(c->qlUsers.count()) >= iMaxUsersPerChannel;
	}
	return false;
}

bool Server::canNest(Channel *newParent, Channel *channel) const {
	const int parentLevel  = newParent ? static_cast< int >(newParent->getLevel()) : -1;
	const int channelDepth = channel ? static_cast< int >(channel->getDepth()) : 0;

	return (parentLevel + channelDepth) < iChannelNestingLimit;
}

WhisperTargetCache Server::createWhisperTargetCacheFor(ServerUser &speaker, const WhisperTarget &target) {
	ZoneScoped;

	QMutexLocker qml(&qmCache);

	WhisperTargetCache cache;

	if (!target.channels.empty()) {
		for (const WhisperTarget::Channel &currentTarget : target.channels) {
			Channel *targetChannel = qhChannels.value(currentTarget.id);

			if (targetChannel) {
				bool includeLinks    = currentTarget.includeLinks && !targetChannel->qhLinks.isEmpty();
				bool includeChildren = currentTarget.includeChildren && !targetChannel->qlChannels.isEmpty();
				bool restrictToGroup = !currentTarget.targetGroup.isEmpty();

				if (!includeLinks && !includeChildren && !restrictToGroup) {
					// Common case
					if (ChanACL::hasPermission(&speaker, targetChannel, ChanACL::Whisper, &acCache)) {
						for (User *p : targetChannel->qlUsers) {
							// Add users of the target channel
							cache.channelTargets.insert(static_cast< ServerUser * >(p));
						}

						for (unsigned int currentSession :
							 m_channelListenerManager.getListenersForChannel(targetChannel->iId)) {
							// Add users that listen to the target channel (duplicates with users directly
							// in this channel are handled further down)
							ServerUser *pDst = static_cast< ServerUser * >(qhUsers.value(currentSession));

							if (pDst) {
								addListener(cache.listeningTargets, *pDst, *targetChannel);
							}
						}
					}
				} else {
					QSet< Channel * > channels;

					if (includeLinks) {
						// allLinks contains the channel itself
						channels = targetChannel->allLinks();
					} else {
						channels.insert(targetChannel);
					}

					if (includeChildren) {
						channels.unite(targetChannel->allChildren());
					}

					// The target group might be changed by a redirect set up via RPC (Ice/gRPC). In that
					// case the shout is sent to the redirection target instead the originally specified group
					const QString &redirect    = speaker.qmWhisperRedirect.value(currentTarget.targetGroup);
					const QString &targetGroup = redirect.isEmpty() ? currentTarget.targetGroup : redirect;

					for (Channel *subTargetChan : channels) {
						if (ChanACL::hasPermission(&speaker, subTargetChan, ChanACL::Whisper, &acCache)) {
							for (User *p : subTargetChan->qlUsers) {
								ServerUser *su = static_cast< ServerUser * >(p);

								if (!restrictToGroup
									|| Group::appliesToUser(*subTargetChan, *subTargetChan, targetGroup, *su)) {
									cache.channelTargets.insert(su);
								}
							}

							for (unsigned int currentSession :
								 m_channelListenerManager.getListenersForChannel(subTargetChan->iId)) {
								ServerUser *pDst = static_cast< ServerUser * >(qhUsers.value(currentSession));

								if (pDst
									&& (!restrictToGroup
										|| Group::appliesToUser(*subTargetChan, *subTargetChan, targetGroup, *pDst))) {
									// Only send audio to listener if the user exists and it is in the group the
									// speech is directed at (if any)
									addListener(cache.listeningTargets, *pDst, *subTargetChan);
								}
							}
						}
					}
				}
			}
		}
	}

	for (unsigned int id : target.sessions) {
		ServerUser *pDst = qhUsers.value(id);
		if (pDst && ChanACL::hasPermission(&speaker, pDst->cChannel, ChanACL::Whisper, &acCache)
			&& !cache.channelTargets.contains(pDst))
			cache.directTargets.insert(pDst);
	}

	// Make sure the speaker themselves is not contained in these lists
	cache.channelTargets.remove(&speaker);
	cache.directTargets.remove(&speaker);
	cache.listeningTargets.remove(&speaker);

	return cache;
}

/// @return UserID of authenticated user, -1 for authentication failures, -2 for unknown user (fallthrough),
///         -3 for authentication failures where the data could (temporarily) not be verified.
int Server::authenticate(QString &name, const QString &password, int sessionId, const QStringList &emails,
						 const QString &certhash, bool certificatePassedVerification,
						 const QList< QSslCertificate > &certs) {
	constexpr const int AUTHENTICATION_FAILED  = -1;
	constexpr const int UNKNOWN_USER           = -2;
	constexpr const int TEMPORARY_UNVERIFIABLE = -3;

	int userID = bForceExternalAuth ? TEMPORARY_UNVERIFIABLE : UNKNOWN_USER;

	emit authenticateSig(userID, name, sessionId, certs, certhash, certificatePassedVerification, password);

	if (userID < UNKNOWN_USER) {
		// External authentication is required, but could not be performed
		static_assert(TEMPORARY_UNVERIFIABLE < UNKNOWN_USER, "Assumption for program logic violated");
		return TEMPORARY_UNVERIFIABLE;
	}

	if (userID >= AUTHENTICATION_FAILED) {
		// External authenticator handled authentication
		static_assert(AUTHENTICATION_FAILED == -1,
					  "AUTHENTICATION_FAILURE is expected to be first invalid (negative) ID");
		return userID;
	} else {
		// No authentication performed externally -> use internal method
		int knownUserID = m_dbWrapper.registeredUserNameToID(iServerNum, name.toStdString());

		bool usedReservedName = knownUserID >= 0;

		if (usedReservedName) {
			// There exists a registered user with the given name
			::mumble::server::db::DBUserData userData =
				m_dbWrapper.getRegisteredUserData(iServerNum, static_cast< unsigned int >(knownUserID));

			if (!userData.password.passwordHash.empty()) {
				// User has password-based authentication enabled
				if (userData.password.kdfIterations <= 0) {
					// If kdfIterations is <=0 this means this is an old-style SHA1 hash
					// that hasn't been converted yet. Or we are operating in legacy mode.
					if (getLegacyPasswordHash(password).toStdString() == userData.password.passwordHash) {
						// Password matched
						userID = knownUserID;

						if (!Meta::mp->legacyPasswordHash) {
							// Upgrade this user account to the newer hashing system
							QMap< int, QString > properties;
							properties.insert(static_cast< int >(::mumble::server::db::UserProperty::Password),
											  password);
							properties.insert(static_cast< int >(::mumble::server::db::UserProperty::kdfIterations),
											  QString::number(Meta::mp->kdfIterations));

							if (!setUserProperties(userID, properties)) {
								qWarning("Failed to upgrade user account to PBKDF2 hash -> rejecting login");
								return AUTHENTICATION_FAILED;
							}
						}
					} else {
						// Wrong password
						return AUTHENTICATION_FAILED;
					}
				} else {
					// User uses modern PBKDF2 verification
					if (PBKDF2::getHash(QString::fromStdString(userData.password.salt), password,
										static_cast< int >(userData.password.kdfIterations))
							.toStdString()
						== userData.password.passwordHash) {
						// Password matched
						userID = knownUserID;

						if (Meta::mp->legacyPasswordHash) {
							// Downgrade to old SHA1 password hash
							QMap< int, QString > properties;
							properties.insert(static_cast< int >(::mumble::server::db::UserProperty::Password),
											  password);

							if (!setUserProperties(userID, properties)) {
								qWarning("Failed to downgrade user account to legacy hash -> rejecting login");
								return AUTHENTICATION_FAILED;
							}
						} else if (static_cast< int >(userData.password.kdfIterations) != Meta::mp->kdfIterations) {
							// User's kdfIterations doesn't match the global setting -> update it
							QMap< int, QString > properties;
							properties.insert(static_cast< int >(::mumble::server::db::UserProperty::Password),
											  password);
							properties.insert(static_cast< int >(::mumble::server::db::UserProperty::kdfIterations),
											  QString::number(Meta::mp->kdfIterations));

							if (!setUserProperties(userID, properties)) {
								qWarning("Failed to update user PBKDF2 to new iteration count -> rejecting login");
								return AUTHENTICATION_FAILED;
							}
						}
					} else {
						// Wrong password
						return AUTHENTICATION_FAILED;
					}
				}
			} else if (knownUserID == Mumble::SUPERUSER_ID) {
				// We force SuperUser to use password authentication
				return AUTHENTICATION_FAILED;
			}
		}

		if (userID < 0 && certhash.isEmpty()) {
			// The only alternative to password-based authentication is the one based on certificates.
			// If none was provided and password authentication did not apply, then we report that
			// we don't know this user - UNLESS the requested name belongs to a registered account.
			// In that case we must fail as AUTHENTICATION_FAILED to prevent impersonating that user.
			return usedReservedName ? AUTHENTICATION_FAILED : UNKNOWN_USER;
		}

		if (userID < 0) {
			// Use certificate-based authentication
			std::optional< unsigned int > potentialID =
				m_dbWrapper.findRegisteredUserByCert(iServerNum, certhash.toStdString());

			if (potentialID) {
				// A user with the given certHash has been found
				userID = static_cast< int >(potentialID.value());
			} else if (certificatePassedVerification) {
				// The certificate match did not yield a match in our DB. However, the user provided us with a strong
				// certificate (that means that the certificate has passed all verification - that means that this has
				// to be a proper certificate issued by a trusted certificate authority). The reason why this matters is
				// that such certificates come with an expiration date and therefore have to be renewed every now and
				// then. Such renewal will of course change the certificate's hash. However, such certificates may
				// contain an email address. If this was the case for this user, we use the email instead of the
				// certificate itself for authentication. Mind you, this is only valid because the certificate (and thus
				// the email within) has been verified by a certificate authority.
				for (const QString &currentMail : emails) {
					if (currentMail.isEmpty()) {
						continue;
					}

					potentialID = m_dbWrapper.findRegisteredUserByEmail(iServerNum, currentMail.toStdString());
					if (potentialID) {
						userID = static_cast< int >(potentialID.value());
						break;
					}
				}
			}

			if (userID == Mumble::SUPERUSER_ID) {
				qWarning("Cert- or Email-based lookup returned SuperUser ID; This violates the requirement of "
						 "SuperUser requiring to use password-based auth -> rejecting login");
				return AUTHENTICATION_FAILED;
			}
		}
		if (userID < 0) {
			// Authentication has failed
			return usedReservedName ? AUTHENTICATION_FAILED : UNKNOWN_USER;
		}

		// Ensure that the user will use the name exactly as we have stored it in our DB.
		::mumble::server::db::DBUserData userData =
			m_dbWrapper.getRegisteredUserData(iServerNum, static_cast< unsigned int >(userID));
		name = QString::fromStdString(userData.name);

		// If provided, store this user's certificate hash
		const bool isSuperUser = static_cast< unsigned int >(userID) == Mumble::SUPERUSER_ID;
		if (!isSuperUser && !certhash.isEmpty()) {
			m_dbWrapper.storeUserProperty(iServerNum, static_cast< unsigned int >(userID),
										  ::mumble::server::db::UserProperty::CertificateHash, certhash.toStdString());
		}
		// If provided, store this user's email
		if (!isSuperUser && !emails.isEmpty()) {
			m_dbWrapper.storeUserProperty(iServerNum, static_cast< unsigned int >(userID),
										  ::mumble::server::db::UserProperty::Email, emails[0].toStdString());
		}
	}

	assert(userID >= 0);

	// Update caches
	qhUserNameCache.remove(userID);
	qhUserIDCache.remove(name);

	return userID;
}

bool Server::setTexture(ServerUser &user, const QByteArray &texture) {
	QByteArray tex;
	if (texture.size() == 600 * 60 * 4) {
		tex = qCompress(texture);
	} else {
		tex = texture;
	}

	hashAssign(user.qbaTexture, user.qbaTextureHash, tex);

	return storeTexture(user, tex);
}

bool Server::storeTexture(const ServerUserInfo &userInfo, const QByteArray &texture) {
	if (userInfo.iId <= 0) {
		return false;
	}

	QByteArray tex;
	if (texture.size() == 600 * 60 * 4) {
		tex = qCompress(texture);
	} else {
		tex = texture;
	}

	int res = -2;
	emit setTextureSig(res, userInfo.iId, tex);
	if (res >= 0) {
		return res > 0;
	}

	m_dbWrapper.storeUserTexture(iServerNum, userInfo);

	return true;
}

void Server::loadTexture(ServerUser &user) {
	if (user.iId <= 0) {
		return;
	}

	QByteArray texture = getTexture(user.iId);

	hashAssign(user.qbaTexture, user.qbaTextureHash, texture);
}

QByteArray Server::getTexture(int userID) {
	if (!isValidUserID(userID)) {
		return {};
	}

	QByteArray texture;
	emit idToTextureSig(texture, userID);

	if (!texture.isNull()) {
		return texture;
	} else {
		return m_dbWrapper.getUserTexture(iServerNum, static_cast< unsigned int >(userID));
	}
}

bool Server::setComment(ServerUser &user, const QString &comment) {
	hashAssign(user.qsComment, user.qbaCommentHash, comment);

	if (user.iId <= 0) {
		return false;
	}

	QMap< int, QString > info;
	info.insert(static_cast< int >(::mumble::server::db::UserProperty::Comment), std::move(comment));

	int res = -2;
	emit setInfoSig(res, user.iId, info);

	if (res >= 0) {
		// Externally handled
		return (res > 0);
	}

	m_dbWrapper.storeUserProperty(iServerNum, static_cast< unsigned int >(user.iId),
								  ::mumble::server::db::UserProperty::Comment,
								  info[static_cast< int >(::mumble::server::db::UserProperty::Comment)].toStdString());

	return true;
}

void Server::loadComment(ServerUser &user) {
	if (user.iId < 0) {
		user.qsComment.clear();
		user.qbaCommentHash.clear();

		return;
	}

	QMap< int, QString > info;

	int res = -2;
	emit getRegistrationSig(res, user.iId, info);

	QString comment;
	if (res >= 0) {
		if (!info.contains(static_cast< int >(::mumble::server::db::UserProperty::Comment))) {
			return;
		}

		comment = std::move(info[static_cast< int >(::mumble::server::db::UserProperty::Comment)]);
	} else {
		comment = QString::fromStdString(m_dbWrapper.getUserProperty(iServerNum, static_cast< unsigned int >(user.iId),
																	 ::mumble::server::db::UserProperty::Comment));
	}

	hashAssign(user.qsComment, user.qbaCommentHash, comment);
}

void Server::addChannelListener(const ServerUser &user, const Channel &channel) {
	if (m_channelListenerManager.isListening(user.uiSession, channel.iId)) {
		return;
	}

	if (user.iId >= 0 && !channel.bTemporary) {
		m_dbWrapper.addChannelListenerIfNotExists(iServerNum, static_cast< unsigned int >(user.iId), channel.iId);

		// If the listener existed already, there might have been a volume adjustment for it stored, which
		// we want to make sure to load
		m_channelListenerManager.setListenerVolumeAdjustment(
			user.uiSession, channel.iId,
			VolumeAdjustment::fromFactor(
				m_dbWrapper.getChannelListenerVolume(iServerNum, static_cast< unsigned int >(user.iId), channel.iId)));
	}

	m_channelListenerManager.addListener(user.uiSession, channel.iId);
}

void Server::setChannelListenerVolume(const ServerUser &user, const Channel &channel, float volume) {
	// We check the ChannelListenerManager first, as this check does not require DB access (which might be slow) and
	// we expect this check to return true for most cases in which this function is called.
	// However, sometimes the DB really is the only entity knowing about a given listener.
	if (m_channelListenerManager.isListening(user.uiSession, channel.iId)
		|| (user.iId >= 0
			&& m_dbWrapper.channelListenerExists(iServerNum, static_cast< unsigned int >(user.iId), channel.iId))) {
		if (user.iId >= 0 && !channel.bTemporary) {
			m_dbWrapper.storeChannelListenerVolume(iServerNum, static_cast< unsigned int >(user.iId), channel.iId,
												   volume);
		}

		m_channelListenerManager.setListenerVolumeAdjustment(user.uiSession, channel.iId,
															 VolumeAdjustment::fromFactor(volume));
	} else {
		log(QString::fromLatin1(
				"Attempted to set volume adjustment on non-existent channel listener (\"%1\" listening to \"%2\")")
				.arg(QString(user))
				.arg(QString(channel)));
	}
}

void Server::disableChannelListener(const ServerUser &user, const Channel &channel) {
	if (!m_channelListenerManager.isListening(user.uiSession, channel.iId)) {
		return;
	}

	if (user.iId >= 0 && !channel.bTemporary) {
		m_dbWrapper.disableChannelListenerIfExists(iServerNum, static_cast< unsigned int >(user.iId), channel.iId);
	}

	m_channelListenerManager.removeListener(user.uiSession, channel.iId);
}

void Server::deleteChannelListener(const ServerUser &user, const Channel &channel) {
	if (user.iId >= 0 && !channel.bTemporary) {
		m_dbWrapper.deleteChannelListener(iServerNum, static_cast< unsigned int >(user.iId), channel.iId);
	}

	m_channelListenerManager.removeListener(user.uiSession, channel.iId);
}

bool Server::channelListenerExists(const ServerUser &user, const Channel &channel) {
	// First the quick check that can confirm existence: ask the manager
	if (m_channelListenerManager.isListening(user.uiSession, channel.iId)) {
		return true;
	}
	if (user.iId < 0) {
		return false;
	}
	// For registered users we might have listeners stored in the DB but which are currently inactive and thus the
	// manager doesn't know about them
	return m_dbWrapper.channelListenerExists(iServerNum, static_cast< unsigned int >(user.iId), channel.iId);
}

QString Server::getRegisteredUserName(int userID) {
	if (!isValidUserID(userID)) {
		return {};
	}

	if (qhUserNameCache.contains(userID)) {
		return qhUserNameCache.value(userID);
	}

	QString name;
	emit idToNameSig(name, userID);

	if (name.isEmpty()) {
		name = QString::fromStdString(m_dbWrapper.getUserName(iServerNum, static_cast< unsigned int >(userID)));

		assert(!name.isEmpty());
	}

	// Cache for re-use
	qhUserIDCache.insert(name, userID);
	qhUserNameCache.insert(userID, name);

	return name;
}

int Server::getRegisteredUserID(const QString &name) {
	if (qhUserIDCache.contains(name)) {
		return qhUserIDCache.value(name);
	}

	// External handling
	int id = -2;
	emit nameToIdSig(id, name);
	if (id == -2) {
		// External handling failed, use internal instead
		if (!validateUserName(name)) {
			return id;
		}

		id = m_dbWrapper.registeredUserNameToID(iServerNum, name.toStdString());

		if (id > 0) {
			qhUserIDCache.insert(name, id);
			qhUserNameCache.insert(id, name);
		}
	}

	return id;
}

bool Server::registerUser(ServerUser &user) {
	int id = registerUser(static_cast< ServerUserInfo & >(user));
	if (id < 0) {
		return false;
	}

	user.iId = id;

	if (!user.cChannel->bTemporary) {
		m_dbWrapper.setLastChannel(iServerNum, user);
	}

	return true;
}

int Server::registerUser(const ServerUserInfo &userInfo) {
	QMap< int, QString > properties;

	properties.insert(static_cast< int >(::mumble::server::db::UserProperty::Name), userInfo.qsName);
	properties.insert(static_cast< int >(::mumble::server::db::UserProperty::CertificateHash), userInfo.qsHash);

	if (!userInfo.qslEmail.isEmpty()) {
		properties.insert(static_cast< int >(::mumble::server::db::UserProperty::Email), userInfo.qslEmail.first());
	}

	// Preliminary checks
	if (userInfo.qsName.isEmpty()) {
		return -3;
	}
	if (!validateUserName(userInfo.qsName)) {
		return -3;
	}

	if (getRegisteredUserID(userInfo.qsName) >= 0) {
		return -1;
	}

	qhUserIDCache.remove(userInfo.qsName);

	int id = -2;

	// Find available user ID via external service
	emit registerUserSig(id, properties);

	if (id == -1) {
		// External indicated failed registration
		return -1;
	}
	if (id < 0) {
		// Get available user ID via internal method
		unsigned int nextID = m_dbWrapper.getNextAvailableUserID(iServerNum);
		assert(nextID < static_cast< unsigned int >(std::numeric_limits< int >::max()));
		id = static_cast< int >(nextID);
	}

	// Insert new user information into our database
	m_dbWrapper.registerUser(iServerNum, userInfo);


	qhUserNameCache.remove(id);

	setUserProperties(id, properties);

	return id;
}

bool Server::setUserProperties(int userID, QMap< int, QString > properties) {
	if (!isValidUserID(userID)) {
		return false;
	}

	int res = -2;

	if (properties.contains(static_cast< int >(::mumble::server::db::UserProperty::Name))) {
		const QString &name = properties.value(static_cast< int >(::mumble::server::db::UserProperty::Name));

		if (name.isEmpty()) {
			return false;
		}

		int id = getRegisteredUserID(name);

		if (id >= 0 && userID != id) {
			return false;
		}

		qhUserIDCache.remove(qhUserNameCache.value(userID));
		qhUserNameCache.remove(userID);
		qhUserIDCache.remove(name);
	}

	emit setInfoSig(res, userID, properties);
	if (res >= 0) {
		return (res > 0);
	}

	::mumble::server::db::DBUserData userData;
	bool updateUserData = false;

	if (properties.contains(static_cast< int >(::mumble::server::db::UserProperty::Password))) {
		const QString password = properties.value(static_cast< int >(::mumble::server::db::UserProperty::Password));

		m_dbWrapper.storeRegisteredUserPassword(
			iServerNum, static_cast< unsigned int >(userID), password,
			properties.value(static_cast< int >(::mumble::server::db::UserProperty::kdfIterations)).toUInt());

		properties.remove(static_cast< int >(::mumble::server::db::UserProperty::Password));
		properties.remove(static_cast< int >(::mumble::server::db::UserProperty::kdfIterations));
	}

	if (properties.contains(static_cast< int >(::mumble::server::db::UserProperty::Name))) {
		userData.name  = properties.value(static_cast< int >(::mumble::server::db::UserProperty::Name)).toStdString();
		updateUserData = true;

		properties.remove(static_cast< int >(::mumble::server::db::UserProperty::Name));
	}

	if (updateUserData) {
		m_dbWrapper.setUserData(iServerNum, static_cast< unsigned int >(userID), userData);
	}

	if (!properties.isEmpty()) {
		// Store remaining properties
		std::vector< std::pair< unsigned int, std::string > > convertedProperties;
		convertedProperties.reserve(static_cast< std::size_t >(properties.size()));

		for (auto it = properties.begin(); it != properties.end(); ++it) {
			convertedProperties.push_back({ static_cast< unsigned int >(it.key()), it.value().toStdString() });
		}

		m_dbWrapper.setUserProperties(iServerNum, static_cast< unsigned int >(userID), convertedProperties);
	}

	return true;
}

QMap< int, QString > Server::getUserProperties(int userID) {
	QMap< int, QString > properties;

	if (!isValidUserID(userID)) {
		return properties;
	}

	// First try external service
	int res = -2;
	emit getRegistrationSig(res, userID, properties);
	if (res >= 0) {
		return properties;
	}

	for (const std::pair< unsigned int, std::string > &currentProp :
		 m_dbWrapper.getUserProperties(iServerNum, static_cast< unsigned int >(userID))) {
		properties.insert(static_cast< int >(currentProp.first), QString::fromStdString(currentProp.second));
	}

	return properties;
}

Channel *Server::createNewChannel(Channel *parent, const QString &name, bool temporary, int position,
								  unsigned int maxUsers) {
	unsigned int id = std::numeric_limits< unsigned int >::max();

	if (temporary) {
		// Temporary channels are not stored in the DB, whose IDs grow upwards from 0. Hence, temporary channel IDs
		// are allocated downwards from the largest possible ID. For backwards compatibility reasons, we can only
		// use std::int32_t (which is what the client-side plugin interface uses; signedness is also required by our Ice
		// interface)
		id = static_cast< unsigned int >(std::numeric_limits< std::int32_t >::max());
		while (qhChannels.contains(id)) {
			--id;
		}
	} else {
		id = m_dbWrapper.getNextAvailableChannelID(iServerNum);
	}

	assert(id != std::numeric_limits< unsigned int >::max());

	Channel *c    = new Channel(id, name, parent);
	c->bTemporary = temporary;
	c->iPosition  = position;
	c->uiMaxUsers = maxUsers;
	qhChannels.insert(id, c);

	if (!temporary) {
		m_dbWrapper.createChannel(iServerNum, *c);
	}

	return c;
}

void Server::linkChannels(Channel &first, Channel &second) {
	{
		QWriteLocker wl(&qrwlVoiceThread);
		first.link(&second);
	}

	if (first.iId == second.iId) {
		return;
	}

	if (first.bTemporary || second.bTemporary) {
		return;
	}

	m_dbWrapper.addChannelLink(iServerNum, first, second);
}

void Server::unlinkChannels(Channel &first, Channel &second) {
	{
		QWriteLocker wl(&qrwlVoiceThread);
		first.unlink(&second);
	}

	if (first.iId == second.iId) {
		return;
	}

	if (first.bTemporary || second.bTemporary) {
		return;
	}

	m_dbWrapper.removeChannelLink(iServerNum, first, second);
}

std::vector< UserInfo > Server::getAllRegisteredUserProperties(QString nameSubstring) {
	// First get the list of users handled by the external authenticator
	QMap< int, QString > rpcUsers;
	emit getRegisteredUsersSig(nameSubstring, rpcUsers);

	std::vector< UserInfo > users;
	for (auto it = rpcUsers.begin(); it != rpcUsers.end(); ++it) {
		users.push_back(UserInfo(it.key(), it.value()));
	}

	// Make the nameSubstring ready to be processed by SQL as a filter
	if (nameSubstring.isEmpty()) {
		// Allow any name
		nameSubstring = "%";
	} else {
		nameSubstring = "%" + nameSubstring + "%";
	}

	m_dbWrapper.addAllRegisteredUserInfoTo(users, iServerNum, nameSubstring.toStdString());

	return users;
}

bool Server::isValidUserID(int userID) {
	return userID >= 0
		   // We first check the name cache for registered users as this is faster than a DB query but can also yield a
		   // definitive positive result
		   && (qhUserNameCache.contains(userID)
			   || m_dbWrapper.registeredUserExists(iServerNum, static_cast< unsigned int >(userID)));
}


#undef SIO_UDP_CONNRESET
#undef SENDTO
