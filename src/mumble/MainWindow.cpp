// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#include "MainWindow.h"

#include "ACL.h"
#include "ACLEditor.h"
#include "About.h"
#include "AudioInput.h"
#include "AudioStats.h"
#include "AudioWizard.h"
#include "BanEditor.h"
#include "Cert.h"
#include "Channel.h"
#include "ConnectDialog.h"
#include "Connection.h"
#include "Database.h"
#include "DeveloperConsole.h"
#include "Log.h"
#include "MumbleConstants.h"
#include "Net.h"
#include "NetworkConfig.h"
#include "GlobalShortcut.h"
#include "GlobalShortcutTypes.h"
#ifdef USE_OVERLAY
#	include "OverlayClient.h"
#	include "OverlayUserGroup.h"
#endif
#include "../SignalCurry.h"
#include "AudioLoopbackSource.h"
#include "AudioOutputScreenShare.h"
#include "CameraVideoSource.h"
#include "VideoSource.h"
#include "ChannelListenerManager.h"
#include "FailedConnectionDialog.h"
#include "ListenerVolumeSlider.h"
#include "Markdown.h"
#include "MenuLabel.h"
#include "PTTButtonWidget.h"
#include "PluginManager.h"
#include "PositionalAudioViewer.h"
#include "QtWidgetUtils.h"
#include "RichTextEditor.h"
#include "Screen.h"
#include "ScreenAudioBroadcaster.h"
#include "ScreenAwake.h"
#include "SearchDialog.h"
#include "ServerHandler.h"
#include "ServerInformation.h"
#include "Settings.h"
#include "SvgIcon.h"
#include "TalkingUI.h"
#include "TextMessage.h"
#include "Themes.h"
#include "Tokens.h"
#include "User.h"
#include "UserEdit.h"
#include "UserInformation.h"
#include "UserLocalNicknameDialog.h"
#include "UserLocalVolumeSlider.h"
#include "UserModel.h"
#include "Utils.h"
#include "VersionCheck.h"
#include "VideoBroadcaster.h"
#include "VideoGrid.h"
#include "VideoStreamDispatcher.h"
#include "VideoWizard.h"
#include "ViewCert.h"
#include "CroppedVideoSource.h"
#include "RegionSelectOverlay.h"
#include "VoiceRecorderDialog.h"
// Screen capture is implemented against DXGI Desktop Duplication, Windows.Graphics.Capture and WASAPI
// loopback, so these headers - and everything below that uses them - exist only on Windows. They are
// added to the build in the WIN32 branch of CMakeLists.txt, and DxgiDisplayVideoSource.h reaches
// <windows.h> by way of win.h, which is what broke the Linux and flatpak builds.
#ifdef Q_OS_WIN
#	include "DxgiDisplayVideoSource.h"
#	include "ScreenSharePickerDialog.h"

#	include <QtGui/QGuiApplication>
#	include <QtGui/QScreen>

#	include <QtWidgets/QTabWidget>
#	include "WasapiLoopbackSource.h"
#	include "WasapiProcessLoopbackSource.h"
#	include "WgcWindowVideoSource.h"
#endif

#ifdef USE_SCREEN_SHARE_PIPEWIRE
#	include "LinuxSharePickerDialog.h"
#	include "PipeWireScreenVideoSource.h"
#endif

#ifdef USE_SCREEN_SHARE_X11
#	include "X11ScreenVideoSource.h"
#endif

#ifdef USE_PULSEAUDIO
#	include "PulseLoopbackSource.h"
#endif

#include "Global.h"

#ifdef Q_OS_WIN
#	include "TaskList.h"
#endif

#ifdef Q_OS_MAC
#	include "AppNap.h"
#endif

#include <QAccessible>
#include <QtCore/QStandardPaths>
#include <QtCore/QUrlQuery>
#include <QtGui/QClipboard>
#include <QtGui/QDesktopServices>
#include <QtGui/QIcon>
#include <QtGui/QImageReader>
#include <QtGui/QScreen>
#include <QtGui/QWindow>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QStyle>
#include <QtWidgets/QToolButton>
#include <QtWidgets/QToolTip>
#include <QtWidgets/QWhatsThis>

#include "widgets/BanDialog.h"
#include "widgets/ResponsiveImageDialog.h"
#include "widgets/SemanticSlider.h"

#ifdef Q_OS_WIN
#	include <dbt.h>
#endif

#include <algorithm>
#include <optional>

#include "widgets/EventFilters.h"

MessageBoxEvent::MessageBoxEvent(QString m) : QEvent(static_cast< QEvent::Type >(MB_QEVENT)) {
	msg = m;
}

OpenURLEvent::OpenURLEvent(QUrl u) : QEvent(static_cast< QEvent::Type >(OU_QEVENT)) {
	url = u;
}

MainWindow::MainWindow(QWidget *p)
	: QMainWindow(p), m_localVolumeLabel(make_qt_unique< MenuLabel >(tr("Local Volume Adjustment:"), this)),
	  m_userLocalVolumeSlider(make_qt_unique< UserLocalVolumeSlider >(this)),
	  m_listenerVolumeSlider(make_qt_unique< ListenerVolumeSlider >(this)) {
	SvgIcon::addSvgPixmapsToIcon(qiIconMuteSelf, QLatin1String("skin:muted_self.svg"));
	SvgIcon::addSvgPixmapsToIcon(qiIconMuteServer, QLatin1String("skin:muted_server.svg"));
	SvgIcon::addSvgPixmapsToIcon(qiIconMuteSuppressed, QLatin1String("skin:muted_suppressed.svg"));
	SvgIcon::addSvgPixmapsToIcon(qiIconMutePushToMute, QLatin1String("skin:muted_pushtomute.svg"));
	SvgIcon::addSvgPixmapsToIcon(qiIconDeafSelf, QLatin1String("skin:deafened_self.svg"));
	SvgIcon::addSvgPixmapsToIcon(qiIconDeafServer, QLatin1String("skin:deafened_server.svg"));
	SvgIcon::addSvgPixmapsToIcon(qiTalkingOff, QLatin1String("skin:talking_off.svg"));
	SvgIcon::addSvgPixmapsToIcon(qiTalkingOn, QLatin1String("skin:talking_on.svg"));
	SvgIcon::addSvgPixmapsToIcon(qiTalkingShout, QLatin1String("skin:talking_alt.svg"));
	SvgIcon::addSvgPixmapsToIcon(qiTalkingWhisper, QLatin1String("skin:talking_whisper.svg"));
	SvgIcon::addSvgPixmapsToIcon(m_iconInformation, QLatin1String("skin:Information_icon.svg"));

#ifdef Q_OS_MAC
	if (QFile::exists(QLatin1String("skin:mumble.icns")))
		qiIcon.addFile(QLatin1String("skin:mumble.icns"));
	else
		SvgIcon::addSvgPixmapsToIcon(qiIcon, QLatin1String("skin:mumble.svg"));
#else
	{
		SvgIcon::addSvgPixmapsToIcon(qiIcon, QLatin1String("skin:mumble.svg"));
	}

	// Set application icon except on MacOSX, where the window-icon
	// shown in the title-bar usually serves as a draggable version of the
	// current open document (i.e. you can copy the open document anywhere
	// simply by dragging this icon).
	qApp->setWindowIcon(qiIcon);

	// Set the icon on the MainWindow directly. This fixes the icon not
	// being set on the MainWindow in certain environments (Ex: GTK+).
	setWindowIcon(qiIcon);
#endif

#ifdef Q_OS_WIN
	uiNewHardware = 1;
#endif
	forceQuit     = false;
	restartOnQuit = false;

	Channel::add(Mumble::ROOT_CHANNEL_ID, tr("Root"));

	aclEdit   = nullptr;
	banEdit   = nullptr;
	userEdit  = nullptr;
	tokenEdit = nullptr;

	voiceRecorderDialog = nullptr;

	qwPTTButtonWidget = nullptr;

	qtReconnect = new QTimer(this);
	qtReconnect->setInterval(10000);
	qtReconnect->setSingleShot(true);
	qtReconnect->setObjectName(QLatin1String("Reconnect"));

	qmUser     = new QMenu(tr("&User"), this);
	qmChannel  = new QMenu(tr("&Channel"), this);
	qmListener = new QMenu(tr("&Listener"), this);

	qmDeveloper = new QMenu(tr("&Developer"), this);

	qaEmpty = new QAction(tr("No action available..."), this);
	qaEmpty->setEnabled(false);

	createActions();
	setupUi(this);
	setupGui();
	connect(qmUser, SIGNAL(aboutToShow()), this, SLOT(qmUser_aboutToShow()));
	connect(qmChannel, SIGNAL(aboutToShow()), this, SLOT(qmChannel_aboutToShow()));
	connect(qmListener, SIGNAL(aboutToShow()), this, SLOT(qmListener_aboutToShow()));
	connect(qteChat, SIGNAL(entered(QString)), this, SLOT(sendChatbarText(QString)));
	connect(qteChat, &ChatbarTextEdit::ctrlEnterPressed, [this](const QString &msg) { sendChatbarText(msg, true); });
	connect(qteChat, SIGNAL(pastedImage(QString)), this, SLOT(sendChatbarMessage(QString)));
#ifdef Q_OS_MACOS
	// Use default preferences icon in the macOS menu bar
	qaConfigDialog->setIconVisibleInMenu(false);
#endif

	QObject::connect(qaServerAddToFavorites, &QAction::triggered, this, &MainWindow::addServerAsFavorite);

	QObject::connect(this, &MainWindow::transmissionModeChanged, this, &MainWindow::updateTransmitModeComboBox);

	// Explicitly add actions to mainwindow so their shortcuts are available
	// if only the main window is visible (e.g. Global::get(). minimal mode)
	addActions(findChildren< QAction * >());

	on_qmServer_aboutToShow();
	on_qmSelf_aboutToShow();
	qmChannel_aboutToShow();
	qmUser_aboutToShow();
	on_qmConfig_aboutToShow();

	qmDeveloper->addAction(qaDeveloperConsole);
	qmDeveloper->addAction(qaPositionalAudioViewer);

	setOnTop(Global::get().s.aotbAlwaysOnTop == Settings::OnTopAlways
			 || (Global::get().s.bMinimalView && Global::get().s.aotbAlwaysOnTop == Settings::OnTopInMinimal)
			 || (!Global::get().s.bMinimalView && Global::get().s.aotbAlwaysOnTop == Settings::OnTopInNormal));

	QObject::connect(this, &MainWindow::serverSynchronized, Global::get().pluginManager,
					 &PluginManager::on_serverSynchronized);

	// Set up initial client side talking state without the need for the user to do anything.
	// This will, for example, make sure the correct status tray icon is used on connect.
	QObject::connect(this, &MainWindow::serverSynchronized, this, &MainWindow::userStateChanged);

	QObject::connect(this, &MainWindow::channelStateChanged, this, &MainWindow::on_channelStateChanged);

	QAccessible::installFactory(AccessibleSlider::semanticSliderFactory);
}

// Loading a state that was stored by a different version of Qt can lead to a crash.
// This function calculates the state version based on Qt's version and MainWindow.ui's hash (provided through CMake).
// That way we also avoid potentially causing bugs/glitches when there are changes to MainWindow's widgets.
constexpr int MainWindow::stateVersion() {
	return MUMBLE_MAINWINDOW_UI_HASH ^ QT_VERSION;
}

void MainWindow::createActions() {
	gsPushTalk = new GlobalShortcut(this, GlobalShortcutType::PushToTalk, tr("Push-to-Talk", "Global Shortcut"));
	gsPushTalk->setObjectName(QLatin1String("PushToTalk"));
	gsPushTalk->qsToolTip   = tr("Push and hold this button to send voice.", "Global Shortcut");
	gsPushTalk->qsWhatsThis = tr(
		"This configures the push-to-talk button, and as long as you hold this button down, you will transmit voice.",
		"Global Shortcut");


	gsResetAudio =
		new GlobalShortcut(this, GlobalShortcutType::ResetAudio, tr("Reset Audio Processor", "Global Shortcut"));
	gsResetAudio->setObjectName(QLatin1String("ResetAudio"));

	gsMuteSelf = new GlobalShortcut(this, GlobalShortcutType::MuteSelf, tr("Mute Self", "Global Shortcut"), 0);
	gsMuteSelf->setObjectName(QLatin1String("gsMuteSelf"));
	gsMuteSelf->qsToolTip = tr("Set self-mute status.", "Global Shortcut");
	gsMuteSelf->qsWhatsThis =
		tr("This will set or toggle your muted status. If you turn this off, you will also disable self-deafen.",
		   "Global Shortcut");

	gsDeafSelf = new GlobalShortcut(this, GlobalShortcutType::DeafenSelf, tr("Deafen Self", "Global Shortcut"), 0);
	gsDeafSelf->setObjectName(QLatin1String("gsDeafSelf"));
	gsDeafSelf->qsToolTip = tr("Set self-deafen status.", "Global Shortcut");
	gsDeafSelf->qsWhatsThis =
		tr("This will set or toggle your deafened status. If you turn this on, you will also enable self-mute.",
		   "Global Shortcut");

	gsUnlink = new GlobalShortcut(this, GlobalShortcutType::UnlinkPlugin, tr("Unlink Plugin", "Global Shortcut"));
	gsUnlink->setObjectName(QLatin1String("UnlinkPlugin"));

	gsPushMute = new GlobalShortcut(this, GlobalShortcutType::PushToMute, tr("Push-to-Mute", "Global Shortcut"));
	gsPushMute->setObjectName(QLatin1String("PushToMute"));

	gsJoinChannel = new GlobalShortcut(this, GlobalShortcutType::JoinChannel, tr("Join Channel", "Global Shortcut"));
	gsJoinChannel->setObjectName(QLatin1String("MetaChannel"));
	gsJoinChannel->qsToolTip = tr("Use in conjunction with Whisper to.", "Global Shortcut");

	gsListenChannel =
		new GlobalShortcut(this, GlobalShortcutType::ListenToChannel, tr("Listen to Channel", "Global Shortcut"),
						   QVariant::fromValue(ChannelTarget()));
	gsListenChannel->setObjectName(QLatin1String("gsListenChannel"));
	gsListenChannel->qsToolTip = tr("Toggles listening to the given channel.", "Global Shortcut");

#ifdef USE_OVERLAY
	gsToggleOverlay =
		new GlobalShortcut(this, GlobalShortcutType::ToggleOverlay, tr("Toggle Overlay", "Global Shortcut"));
	gsToggleOverlay->setObjectName(QLatin1String("ToggleOverlay"));
	gsToggleOverlay->qsToolTip   = tr("Toggle state of in-game overlay.", "Global Shortcut");
	gsToggleOverlay->qsWhatsThis = tr("This will switch the states of the in-game overlay.", "Global Shortcut");

	connect(gsToggleOverlay, SIGNAL(down(QVariant)), Global::get().o, SLOT(toggleShow()));
#endif

	gsMinimal =
		new GlobalShortcut(this, GlobalShortcutType::ToggleMinimalView, tr("Toggle Minimal", "Global Shortcut"));
	gsMinimal->setObjectName(QLatin1String("ToggleMinimal"));

	gsVolumeUp = new GlobalShortcut(this, GlobalShortcutType::VolumeUp, tr("Volume Up (+10%)", "Global Shortcut"));
	gsVolumeUp->setObjectName(QLatin1String("VolumeUp"));

	gsVolumeDown =
		new GlobalShortcut(this, GlobalShortcutType::VolumeDown, tr("Volume Down (-10%)", "Global Shortcut"));
	gsVolumeDown->setObjectName(QLatin1String("VolumeDown"));

	gsWhisper = new GlobalShortcut(this, GlobalShortcutType::Whisper_Shout, tr("Whisper/Shout"),
								   QVariant::fromValue(ShortcutTarget()));
	gsWhisper->setObjectName(QLatin1String("gsWhisper"));

	gsLinkChannel = new GlobalShortcut(this, GlobalShortcutType::LinkChannel, tr("Link Channel", "Global Shortcut"));
	gsLinkChannel->setObjectName(QLatin1String("MetaLink"));
	gsLinkChannel->qsToolTip = tr("Use in conjunction with Whisper to.", "Global Shortcut");

	gsCycleTransmitMode =
		new GlobalShortcut(this, GlobalShortcutType::CycleTransmitMode, tr("Cycle Transmit Mode", "Global Shortcut"));
	gsCycleTransmitMode->setObjectName(QLatin1String("gsCycleTransmitMode"));

	gsToggleMainWindowVisibility = new GlobalShortcut(this, GlobalShortcutType::ToggleMainWindowVisibility,
													  tr("Hide/show main window", "Global Shortcut"));
	gsToggleMainWindowVisibility->setObjectName(QLatin1String("gsToggleMainWindowVisibility"));

	gsTransmitModePushToTalk = new GlobalShortcut(this, GlobalShortcutType::UsePushToTalk,
												  tr("Set Transmit Mode to Push-To-Talk", "Global Shortcut"));
	gsTransmitModePushToTalk->setObjectName(QLatin1String("gsTransmitModePushToTalk"));

	gsTransmitModeContinuous = new GlobalShortcut(this, GlobalShortcutType::UseContinous,
												  tr("Set Transmit Mode to Continuous", "Global Shortcut"));
	gsTransmitModeContinuous->setObjectName(QLatin1String("gsTransmitModeContinuous"));

	gsTransmitModeVAD =
		new GlobalShortcut(this, GlobalShortcutType::UseVAD, tr("Set Transmit Mode to VAD", "Global Shortcut"));
	gsTransmitModeVAD->setObjectName(QLatin1String("gsTransmitModeVAD"));

	gsSendTextMessage = new GlobalShortcut(this, GlobalShortcutType::SendTextMessage,
										   tr("Send Text Message", "Global Shortcut"), QVariant(QString()));
	gsSendTextMessage->setObjectName(QLatin1String("gsSendTextMessage"));

	gsSendClipboardTextMessage = new GlobalShortcut(this, GlobalShortcutType::SendTextMessageClipboard,
													tr("Send Clipboard Text Message", "Global Shortcut"));
	gsSendClipboardTextMessage->setObjectName(QLatin1String("gsSendClipboardTextMessage"));
	gsSendClipboardTextMessage->qsWhatsThis =
		tr("This will send your Clipboard content to the channel you are currently in.", "Global Shortcut");

	gsToggleTalkingUI =
		new GlobalShortcut(this, GlobalShortcutType::ToggleTalkingUI, tr("Toggle TalkingUI", "Global shortcut"));
	gsToggleTalkingUI->setObjectName(QLatin1String("gsToggleTalkingUI"));
	gsToggleTalkingUI->qsWhatsThis = tr("Toggles the visibility of the TalkingUI.", "Global Shortcut");

	gsToggleSearch =
		new GlobalShortcut(this, GlobalShortcutType::ToggleSearch, tr("Toggle search dialog", "Global Shortcut"));
	gsToggleSearch->setObjectName(QLatin1String("gsToggleSearch"));
	gsToggleSearch->qsWhatsThis =
		tr("This will open or close the search dialog depending on whether it is currently opened already");

	gsServerConnect =
		new GlobalShortcut(this, GlobalShortcutType::ServerConnect, tr("Connect to a server", "Global Shortcut"));
	gsServerConnect->setObjectName(QLatin1String("gsServerConnect"));
	gsServerConnect->qsWhatsThis = tr("This will open the server connection dialog", "Global Shortcut");

	gsServerDisconnect =
		new GlobalShortcut(this, GlobalShortcutType::ServerDisconnect, tr("Disconnect from server", "Global Shortcut"));
	gsServerDisconnect->setObjectName(QLatin1String("gsServerDisconnect"));
	gsServerDisconnect->qsWhatsThis = tr("This will disconnect you from the server", "Global Shortcut");

	gsServerInformation = new GlobalShortcut(this, GlobalShortcutType::ServerInformation,
											 tr("Open server information", "Global Shortcut"));
	gsServerInformation->setObjectName(QLatin1String("gsServerInformation"));
	gsServerInformation->qsWhatsThis = tr("This will show information about the server connection", "Global Shortcut");

	gsServerTokens =
		new GlobalShortcut(this, GlobalShortcutType::ServerTokens, tr("Open server tokens", "Global Shortcut"));
	gsServerTokens->setObjectName(QLatin1String("gsServerTokens"));
	gsServerTokens->qsWhatsThis = tr("This will open the server tokens dialog", "Global Shortcut");

	gsServerUserList =
		new GlobalShortcut(this, GlobalShortcutType::ServerUserList, tr("Open server user list", "Global Shortcut"));
	gsServerUserList->setObjectName(QLatin1String("gsServerUserList"));
	gsServerUserList->qsWhatsThis = tr("This will open the server user list dialog", "Global Shortcut");

	gsServerBanList =
		new GlobalShortcut(this, GlobalShortcutType::ServerBanList, tr("Open server ban list", "Global Shortcut"));
	gsServerBanList->setObjectName(QLatin1String("gsServerBanList"));
	gsServerBanList->qsWhatsThis = tr("This will open the server ban list dialog", "Global Shortcut");

	gsSelfPrioritySpeaker = new GlobalShortcut(this, GlobalShortcutType::SelfPrioritySpeaker,
											   tr("Toggle priority speaker", "Global Shortcut"));
	gsSelfPrioritySpeaker->setObjectName(QLatin1String("gsSelfPrioritySpeaker"));
	gsSelfPrioritySpeaker->qsWhatsThis = tr("This will enable/disable the priority speaker", "Global Shortcut");

	gsRecording =
		new GlobalShortcut(this, GlobalShortcutType::Recording, tr("Open recording dialog", "Global Shortcut"));
	gsRecording->setObjectName(QLatin1String("gsRecording"));
	gsRecording->qsWhatsThis = tr("This will open the recording dialog");

	gsSelfComment = new GlobalShortcut(this, GlobalShortcutType::SelfComment, tr("Change comment", "Global Shortcut"));
	gsSelfComment->setObjectName(QLatin1String("gsSelfComment"));
	gsSelfComment->qsWhatsThis = tr("This will open the change comment dialog");

	gsServerTexture =
		new GlobalShortcut(this, GlobalShortcutType::ServerTexture, tr("Change avatar", "Global Shortcut"));
	gsServerTexture->setObjectName(QLatin1String("gsServerTexture"));
	gsServerTexture->qsWhatsThis = tr("This will open your file explorer to change your avatar image on this server");

	gsServerTextureRemove =
		new GlobalShortcut(this, GlobalShortcutType::ServerTextureRemove, tr("Remove avatar", "Global Shortcut"));
	gsServerTextureRemove->setObjectName(QLatin1String("gsServerTextureRemove"));
	gsServerTextureRemove->qsWhatsThis = tr("This will reset your avatar on the server");

	gsSelfRegister =
		new GlobalShortcut(this, GlobalShortcutType::SelfRegister, tr("Register on the server", "Global Shortcut"));
	gsSelfRegister->setObjectName(QLatin1String("gsSelfRegister"));
	gsSelfRegister->qsWhatsThis = tr("This will register you on the server");

	gsAudioStats = new GlobalShortcut(this, GlobalShortcutType::AudioStats, tr("Audio statistics", "Global Shortcut"));
	gsAudioStats->setObjectName(QLatin1String("gsAudioStats"));
	gsAudioStats->qsWhatsThis = tr("This will open the audio statistics dialog");

	gsConfigDialog = new GlobalShortcut(this, GlobalShortcutType::ConfigDialog, tr("Open settings", "Global Shortcut"));
	gsConfigDialog->setObjectName(QLatin1String("gsConfigDialog"));
	gsConfigDialog->qsWhatsThis = tr("This will open the settings dialog");

	gsAudioWizard =
		new GlobalShortcut(this, GlobalShortcutType::AudioWizard, tr("Start audio wizard", "Global Shortcut"));
	gsAudioWizard->setObjectName(QLatin1String("gsAudioWizard"));
	gsAudioWizard->qsWhatsThis = tr("This will open the audio wizard dialog");

	gsConfigCert =
		new GlobalShortcut(this, GlobalShortcutType::ConfigCert, tr("Start certificate wizard", "Global Shortcut"));
	gsConfigCert->setObjectName(QLatin1String("gsConfigCert"));
	gsConfigCert->qsWhatsThis = tr("This will open the certificate wizard dialog");

	gsAudioTTS = new GlobalShortcut(this, GlobalShortcutType::AudioTTS, tr("Toggle text to speech", "Global Shortcut"));
	gsAudioTTS->setObjectName(QLatin1String("gsAudioTTS"));
	gsAudioTTS->qsWhatsThis = tr("This will enable/disable the text to speech");

	gsHelpAbout = new GlobalShortcut(this, GlobalShortcutType::HelpAbout, tr("Open about dialog", "Global Shortcut"));
	gsHelpAbout->setObjectName(QLatin1String("gsHelpAbout"));
	gsHelpAbout->qsWhatsThis = tr("This will open the about dialog");

	gsHelpAboutQt =
		new GlobalShortcut(this, GlobalShortcutType::HelpAboutQt, tr("Open about Qt dialog", "Global Shortcut"));
	gsHelpAboutQt->setObjectName(QLatin1String("gsHelpAboutQt"));
	gsHelpAboutQt->qsWhatsThis = tr("This will open the about Qt dialog");

	gsHelpVersionCheck =
		new GlobalShortcut(this, GlobalShortcutType::HelpVersionCheck, tr("Check for update", "Global Shortcut"));
	gsHelpVersionCheck->setObjectName(QLatin1String("gsHelpVersionCheck"));
	gsHelpVersionCheck->qsWhatsThis = tr("This will check if mumble is up to date");

	gsTogglePositionalAudio = new GlobalShortcut(this, GlobalShortcutType::TogglePositionalAudio,
												 tr("Toggle positional audio", "Global Shortcut"));
	gsTogglePositionalAudio->setObjectName("gsTogglePositionalAudio");
	gsTogglePositionalAudio->qsWhatsThis = tr("This will toggle positional audio on/off");

	gsMoveBack = new GlobalShortcut(this, GlobalShortcutType::MoveBack, tr("Move back", "Global shortcut"));
	gsMoveBack->setObjectName("gsMoveBack");
	gsMoveBack->qsWhatsThis = tr("This will move you back into your previous channel");

	gsCycleListenerAttenuationMode = new GlobalShortcut(this, GlobalShortcutType::CycleListenerAttenuationMode,
														tr("Cycle listener attenuation mode", "Global shortcut"));
	gsCycleListenerAttenuationMode->setObjectName("gsCycleListenerAttenuationMode");
	gsCycleListenerAttenuationMode->qsWhatsThis =
		tr("This will cycle through the different attenuation modes for channel listeners");

	gsListenerAttenuationUp = new GlobalShortcut(this, GlobalShortcutType::ListenerAttenuationUp,
												 tr("Listener attenuation up (+10%)", "Global shortcut"));
	gsListenerAttenuationUp->setObjectName("gsListenerAttenuationUp");
	gsListenerAttenuationUp->qsWhatsThis =
		tr("This increases the attenuation of channel listeners by 10 percents points");

	gsListenerAttenuationDown = new GlobalShortcut(this, GlobalShortcutType::ListenerAttenuationDown,
												   tr("Listener attenuation down (-10%)", "Global shortcut"));
	gsListenerAttenuationDown->setObjectName("gsListenerAttenuationDown");
	gsListenerAttenuationDown->qsWhatsThis =
		tr("This decreases the attenuation of channel listeners by 10 percents points");

	gsAdaptivePush = new GlobalShortcut(this, GlobalShortcutType::AdaptivePush, tr("Adaptive Push", "Global Shortcut"));
	gsAdaptivePush->setObjectName("gsAdaptivePush");
	gsAdaptivePush->qsToolTip = tr("When using the push-to-talk transmission mode, this will act as the push-to-talk "
								   "action. Otherwise, it will act as a push-to-mute action.",
								   "Global Shortcut");
}

void MainWindow::setupVideoGrid() {
	m_videoGrid = new VideoGrid(this);
	// Decoding off the GUI thread, so that watching a share cannot make the window stutter.
	// MUMBLE_VIDEO_UNTHREADED keeps decoding and encoding on the GUI thread, to measure what threading buys.
	m_videoGrid->setThreadedDecoding(qEnvironmentVariableIsEmpty("MUMBLE_VIDEO_UNTHREADED"));

	// Not a widget, and not shown - it exists purely to pull OpusAudio-coded units off the same
	// video-unit signal the grid listens to and hand them to whatever plays screen-share audio.
	m_videoStreamDispatcher = new VideoStreamDispatcher(this);

	m_videoDock = new QDockWidget(tr("Video"), this);
	m_videoDock->setObjectName(QStringLiteral("qdwVideo"));
	m_videoDock->setWidget(m_videoGrid);

	// Our own title bar rather than the style-drawn one. Every tile a viewer receives repaints the dock, and
	// the style-drawn title bar rebuilds its float/close button icons from scratch on each paint (QStyle::
	// standardIcon, re-read from resources every call): measured at a third of a viewer's CPU while watching
	// a 1080p share. These buttons load their icons once. Mouse events the bar itself does not handle still
	// reach the dock, so dragging it around and undocking it work exactly as before.
	{
		auto *titleBar    = new QWidget(m_videoDock);
		auto *titleLayout = new QHBoxLayout(titleBar);
		titleLayout->setContentsMargins(6, 1, 1, 1);
		titleLayout->setSpacing(1);
		titleLayout->addWidget(new QLabel(m_videoDock->windowTitle(), titleBar));
		titleLayout->addStretch();

		const auto addTitleButton = [&](QStyle::StandardPixmap icon, const QString &tip) {
			auto *button = new QToolButton(titleBar);
			button->setIcon(style()->standardIcon(icon, nullptr, m_videoDock));
			button->setIconSize(QSize(12, 12));
			button->setAutoRaise(true);
			button->setToolTip(tip);
			button->setFocusPolicy(Qt::NoFocus);
			titleLayout->addWidget(button);
			return button;
		};

		QToolButton *floatButton =
			addTitleButton(QStyle::SP_TitleBarNormalButton, tr("Detach or re-attach the video panel"));
		QToolButton *closeButton = addTitleButton(QStyle::SP_TitleBarCloseButton, tr("Close the video panel"));
		connect(floatButton, &QToolButton::clicked, m_videoDock,
				[this]() { m_videoDock->setFloating(!m_videoDock->isFloating()); });
		connect(closeButton, &QToolButton::clicked, m_videoDock, &QDockWidget::close);

		m_videoDock->setTitleBarWidget(titleBar);
	}

	// Across the top rather than down one side: video is what people look at during a call, and a narrow
	// column beside the user tree makes faces too small to read.
	addDockWidget(Qt::TopDockWidgetArea, m_videoDock);

	// Hidden until there is something to show. A permanently empty black panel would be worse than no
	// panel at all for the many users who never touch this.
	m_videoDock->hide();

	// The safety net under msgUserRemove()'s own video cleanup - see pruneDepartedVideoSenders(). That
	// path is the fast one and handles the ordinary case; this one exists because a tile whose owner is
	// gone has no other way to ever leave the grid, and "their frozen last frame is still sitting there"
	// is precisely what users report. Three seconds: fast enough that a departure does not visibly
	// linger, and the check itself is a walk of at most MAX_SENDERS entries against a hash lookup each.
	auto *departedSenderTimer = new QTimer(this);
	connect(departedSenderTimer, &QTimer::timeout, this, &MainWindow::pruneDepartedVideoSenders);
	departedSenderTimer->start(3000);

#ifdef USE_OVERLAY
	// The grid draws the overlay over a fullscreened or popped-out tile but deliberately knows nothing
	// about it - the overlay lives behind USE_OVERLAY and reads the user's configuration out of the global
	// Settings, and a dependency on either would drag the whole client into a class that TestVideoGrid
	// compiles on its own. So the overlay is handed in from here, which already has both.
	m_videoGrid->setOverlaySupport(
		[]() -> QGraphicsItem * {
			// The viewer's own overlay configuration, not a copy: what it shows - talking only, the home
			// channel, linked channels - and where it sits is already their decision, and answering that
			// differently over video would be a second overlay to configure. bShowExamples stays false,
			// so this is the live user list rather than the configuration dialog's sample one.
			return new OverlayUserGroup(&Global::get().s.os);
		},
		[](QGraphicsItem *item, const QSizeF &) {
			// Safe because the only thing that ever reaches here is what the factory above built.
			auto *const group = static_cast< OverlayUserGroup * >(item);

			// A no-op while disconnected: the group needs a self user to decide what to show and returns
			// without touching anything when there is not one.
			group->updateUsers();
			group->updateLayout();
		});

	m_videoGrid->setVideoOverlayEnabled(Global::get().s.bVideoOverlay);

	// The detached window's overlay button asks rather than decides, so that the preference is recorded
	// in one place and survives a restart.
	connect(m_videoGrid, &VideoGrid::videoOverlayToggleRequested, this, [this]() {
		Global::get().s.bVideoOverlay = !Global::get().s.bVideoOverlay;
		m_videoGrid->setVideoOverlayEnabled(Global::get().s.bVideoOverlay);
	});
#endif

	// The grid can tell that a stream's decoder is stuck - a run of undecodable units means its
	// reference frames are gone - but it deliberately knows nothing about the server. The request goes
	// out from here, as a re-subscribe carrying request_keyframe: re-subscribing is idempotent, and the
	// server rate-limits what it relays, so a stuck decoder cannot flood the sender.
	connect(m_videoGrid, &VideoGrid::keyframeNeeded, this, [this](unsigned int senderSession, unsigned int streamID) {
		if (!Global::get().sh) {
			return;
		}

		// Throttled per stream to the same interval the server relays at. Every request is a control
		// message that counts against this client's server-side rate limit, and the server drops what
		// exceeds it *silently* - so an undecodable stream (a sender whose audio and picture collided on
		// one stream id produced ~50 failing units a second) would otherwise drain the bucket and take
		// this client's own announcements, subscriptions and end-of-stream messages with it. That is
		// what "nothing recovers until everyone reconnects" looked like.
		const std::uint64_t key = screenShareAudioKey(senderSession, streamID);
		const qint64 now        = QDateTime::currentMSecsSinceEpoch();
		const auto last         = m_lastKeyframeRequestMsec.find(key);

		if (last != m_lastKeyframeRequestMsec.end() && now - last->second < KEYFRAME_REQUEST_INTERVAL_MSEC) {
			return;
		}

		// Throttled per stream only. An earlier global "one request per second across all streams" cap
		// meant that with two streams stuck at once, a consistently-earlier one could keep starving the
		// other's re-requests; per-stream, each stuck stream re-asks on its own cadence. The server rate-
		// limits the subscribe path, so this cannot be turned into a flood.
		m_lastKeyframeRequestMsec[key] = now;

		qWarning("Video: requesting a keyframe for stream %u/%u", senderSession, streamID);

		MumbleProto::VideoSubscribe mpvs;
		mpvs.set_session(senderSession);
		mpvs.set_stream_id(streamID);
		mpvs.set_subscribe(true);
		mpvs.set_request_keyframe(true);

		Global::get().sh->sendMessage(mpvs);
	});

	connect(m_videoGrid, &VideoGrid::senderCountChanged, this, [this](int count) {
		const bool show = count > 0;

		// Only act on the transition into or out of "something to show". Firing on every count change is
		// what made a fourth person joining - or anyone leaving - snap the dock back to half height for
		// everyone still in the call, throwing away whatever size they had dragged it to.
		if (show == m_videoDockShown) {
			return;
		}

		m_videoDockShown = show;
		m_videoDock->setVisible(show);

		if (show) {
			// Half the window the first time video appears, so video and the conversation below it get
			// equal room. A hidden dock has no meaningful size to divide, so this cannot be done up front.
			resizeDocks({ m_videoDock }, { height() / 2 }, Qt::Vertical);
		}
	});

	// The grid has already updated its own rendering (a placeholder tile, or the picture again) by the
	// time this fires; what is left is telling the server, which is the only thing that can actually stop
	// - or resume - relaying the stream. subscribe=false on a stream this client is not the sender of is
	// simply "stop sending me this", the same message a permission change withdrawal already used.
	connect(m_videoGrid, &VideoGrid::watchToggled, this,
			[this](unsigned int senderSession, unsigned int streamID, bool wantToWatch) {
				if (!Global::get().sh) {
					return;
				}

				MumbleProto::VideoSubscribe mpvs;
				mpvs.set_session(senderSession);
				mpvs.set_stream_id(streamID);
				mpvs.set_subscribe(wantToWatch);
				mpvs.set_request_keyframe(wantToWatch);

				Global::get().sh->sendMessage(mpvs);

				if (m_videoGrid->isScreenStream(senderSession, streamID)) {
					syncScreenShareAudioSubscription(senderSession);
				}

				sendWatchReport(senderSession, streamID, wantToWatch);
			});

	// A camera frame that never arrived at all: ask for it again rather than waiting for a keyframe.
	connect(m_videoGrid, &VideoGrid::retransmitNeeded, this,
			[](unsigned int senderSession, unsigned int streamID, quint64 frameNumber) {
				if (Global::get().sh && Global::get().sh->isRunning()) {
					Global::get().sh->requestVideoRetransmission(senderSession, streamID, frameNumber);
				}
			});

	connect(m_videoGrid, &VideoGrid::unitsRetransmitNeeded, this,
			[](unsigned int senderSession, unsigned int streamID, quint64 frameNumber,
			   const QList< unsigned int > &unitIDs) {
				if (Global::get().sh && Global::get().sh->isRunning()) {
					Global::get().sh->requestVideoUnitsRetransmission(senderSession, streamID, frameNumber, unitIDs);
				}
			});

	connect(m_videoGrid, &VideoGrid::volumeChanged, this, [this](unsigned int senderSession, float multiplier) {
		setScreenShareVolumeForSender(senderSession, multiplier);

		m_volumeReportPending.insert(senderSession);
		m_volumeReportTimer->start();
	});

	m_volumeReportTimer = new QTimer(this);
	m_volumeReportTimer->setSingleShot(true);
	m_volumeReportTimer->setInterval(600);
	connect(m_volumeReportTimer, &QTimer::timeout, this, [this]() {
		for (const unsigned int senderSession : m_volumeReportPending) {
			for (const std::uint64_t key : m_reportedWatching) {
				if ((key >> 32) == senderSession) {
					sendWatchReport(senderSession, static_cast< unsigned int >(key & 0xffffffffu), true);
				}
			}
		}
		m_volumeReportPending.clear();
	});

	// Congestion control runs once a second: as a sender it moves each outgoing stream's encoder bitrate to
	// match the viewers' reported loss, and as a viewer it reports this client's own reception loss back to
	// each watched stream's sender. Cheap when nothing is shared or watched, so it simply always runs.
	m_videoCongestionTimer = new QTimer(this);
	m_videoCongestionTimer->setInterval(1000);
	connect(m_videoCongestionTimer, &QTimer::timeout, this, &MainWindow::onVideoCongestionTick);
	m_videoCongestionTimer->start();

	// A stream the grid gave up on for having gone silent too long - see VideoGrid's stale-stream
	// watchdog. Ordinarily msgUserRemove is what withdraws a departed sender's subscription (see
	// Messages.cpp); this exists specifically for the case that message never arrives at all - the
	// sender's own client crashed in a way that also stopped the server from ever noticing it
	// disconnected, so nothing tells this client to stop asking for a stream nobody is sending any more.
	// Same unsubscribe watchToggled(false) sends; the difference is only who initiated it.
	connect(m_videoGrid, &VideoGrid::streamWentStale, this, [this](unsigned int senderSession, unsigned int streamID) {
		// By name where one is known: this message is read at the moment somebody's client died, which is
		// exactly when "session 7" tells the reader nothing they can act on.
		const QString who = m_videoGrid ? m_videoGrid->senderName(senderSession) : QString();

		Global::get().l->log(Log::Warning,
							 who.isEmpty()
								 ? tr("A shared stream from session %1 went silent and was dropped.").arg(senderSession)
								 : tr("%1's shared stream went silent and was dropped.").arg(who.toHtmlEscaped()));

		if (!Global::get().sh) {
			return;
		}

		MumbleProto::VideoSubscribe mpvs;
		mpvs.set_session(senderSession);
		mpvs.set_stream_id(streamID);
		mpvs.set_subscribe(false);

		Global::get().sh->sendMessage(mpvs);
	});
}

void MainWindow::setupVideoBroadcast() {
	m_videoBroadcaster = new VideoBroadcaster(this);
	// Encoding off the GUI thread, so that it cannot make the window stutter - see setThreadedEncoding().
	m_videoBroadcaster->setThreadedEncoding(qEnvironmentVariableIsEmpty("MUMBLE_VIDEO_UNTHREADED"));
	m_videoBroadcaster->setNextStreamID(allocateStreamID());
	m_videoBroadcaster->setStreamIDAllocator([this]() { return allocateStreamID(); });
	connect(m_videoBroadcaster, &VideoBroadcaster::streamResized, this,
			[this](unsigned int previousID, unsigned int streamID, QSize size) {
				announceVideoResize(m_videoBroadcaster, MumbleProto::VideoState_SourceKind_Camera, previousID, streamID,
									size);
			});

	m_shareCameraAction = new QAction(tr("Share &Camera"), this);
	m_shareCameraAction->setCheckable(true);
	m_shareCameraAction->setStatusTip(tr("Share your camera with this channel"));

	// Off and On rather than one icon plus the button's pressed state: on most styles a checked tool
	// button is a subtle background tint, which is far too quiet for "your camera is live".
	QIcon cameraIcon;
	cameraIcon.addFile(QLatin1String("skin:actions/camera-video.svg"), QSize(), QIcon::Normal, QIcon::Off);
	cameraIcon.addFile(QLatin1String("skin:actions/camera-video-active.svg"), QSize(), QIcon::Normal, QIcon::On);
	m_shareCameraAction->setIcon(cameraIcon);
	// The menu keeps its text alone, as every other entry there does.
	m_shareCameraAction->setIconVisibleInMenu(false);

	qmSelf->addSeparator();
	qmSelf->addAction(m_shareCameraAction);

	// Next to mute, deafen and record: the toolbar is where the things you toggle mid-conversation live,
	// and sharing a camera belongs with them rather than three levels into a menu. Placed by position
	// relative to the recording button rather than before a named later action, so it stays in that
	// group even if the toolbar is rearranged; a null "before" simply appends.
	const QList< QAction * > toolbarActions = qtIconToolbar->actions();
	const qsizetype afterRecording          = toolbarActions.indexOf(qaRecording) + 1;
	qtIconToolbar->insertAction(
		afterRecording > 0 && afterRecording < toolbarActions.size() ? toolbarActions.at(afterRecording) : nullptr,
		m_shareCameraAction);

	// Beside the audio wizard, because it answers the same kind of question for the other medium.
	m_videoWizardAction = new QAction(tr("&Video Wizard"), this);
	m_videoWizardAction->setStatusTip(tr("Guided setup for sharing video"));

	// Not added to qmConfig here: on_qmConfig_aboutToShow() empties that menu and rebuilds it from a
	// fixed list every time it opens, so an entry added once is gone before the window is first shown.
	// It is added there, beside the audio wizard.

	connect(m_videoWizardAction, &QAction::triggered, this, &MainWindow::openVideoWizardDialog);

	connect(m_shareCameraAction, &QAction::triggered, this, &MainWindow::toggleCameraShare);

	// Keeps the menu item honest if capture stops on its own, for instance because the camera was
	// unplugged.
	connect(m_videoBroadcaster, &VideoBroadcaster::activeChanged, this, [this](bool active) {
		m_shareCameraAction->setChecked(active);
		refreshShareActions();
	});

	connect(m_videoBroadcaster, &VideoBroadcaster::failed, this, [this](const QString &reason) {
		Global::get().l->log(Log::Warning, tr("Camera sharing stopped: %1").arg(reason));

		// The announcement went out when sharing started; a failure has to take it back, or the server
		// keeps routing a dead stream and every viewer stares at a frozen last frame. The explicit
		// unshare path does this in toggleCameraShare - failures must not be the one path that skips it.
		if (Global::get().sh && Global::get().sh->isRunning()) {
			MumbleProto::VideoState end;
			end.set_stream_id(m_videoBroadcaster->streamID());
			end.set_active(false);
			Global::get().sh->sendMessage(end);
		}
	});

	// Your own camera, shown alongside everyone else's, in its own permanently reserved cell - separate
	// from the screen share's below, so sharing both at once shows both rather than one overwriting the
	// other's preview.
	connect(m_videoBroadcaster, &VideoBroadcaster::previewFrame, m_videoGrid, &VideoGrid::setSelfCameraFrame);

	connect(m_videoBroadcaster, &VideoBroadcaster::activeChanged, m_videoGrid, [this](bool active) {
		if (!active) {
			m_videoGrid->clearSelfCameraFrame();
		}
		refreshOwnViewers();
	});

	connect(m_videoBroadcaster, &VideoBroadcaster::unitReady, this,
			[](const Mumble::Protocol::VideoUnitHeader &header, const QByteArray &payload) {
				if (Global::get().sh) {
					Global::get().sh->sendVideoUnit(header, payload);
				}
			});
}

/// The protocol codec a broadcaster's codec number (see VideoBroadcaster::setCodec()) is announced as.
static MumbleProto::VideoState_Codec announcedCodec(int codec) {
	switch (codec) {
		case VideoBroadcaster::CODEC_TILED:
			return MumbleProto::VideoState_Codec_TiledImage;
		case VideoBroadcaster::CODEC_H264:
			return MumbleProto::VideoState_Codec_H264;
		case VideoBroadcaster::CODEC_VP9:
			return MumbleProto::VideoState_Codec_VP9;
		default:
			return MumbleProto::VideoState_Codec_VP8;
	}
}

/// Sets VideoState.source_name for an announcement we are about to send - deliberately to nothing.
///
/// The name of a shared source is its window or application title, which is often sensitive: it reads
/// "Firefox - Online Banking", "Signal - Mum", "Spotify" and the like. Today no receiving client ever
/// displays it (the only reader is the server, which merely length-clamps and relays it), so putting it in
/// the channel-wide VideoState announcement leaks it to everyone in the channel - watchers and
/// non-watchers alike - and buys nothing. We therefore send no source name at all. Should a future
/// "show what is being shared" feature want this label, it must relay it to that stream's subscribers
/// only, never broadcast it channel-wide; centralising the decision here is what makes that a one-line
/// change rather than a hunt through every announcement site.
static void setPrivacySafeSourceName(MumbleProto::VideoState &) {
	// Intentionally empty. See the comment above before adding anything here.
}

/// The codec a new screen share uses: H.264 when the settings allow it and a hardware encoder opens on this
/// machine - the graphics card does the work, as with Discord's Go Live - and VP9 in its screen-content mode
/// otherwise, which needs no graphics card and about half the bitrate for the same picture (see
/// VpxCodec.h). Never VP8 or TiledImage any more: VP8 has no screen tuning, and TiledImage cost 17-77 Mbit/s
/// the moment anything moved.
static int screenShareCodec(const Settings &settings) {
#ifdef USE_H264
	if (settings.screenShareCodec != 1 && H264Encoder::isAvailable()) {
		return VideoBroadcaster::CODEC_H264;
	}
#else
	Q_UNUSED(settings);
#endif
	return VideoBroadcaster::CODEC_VP9;
}

/// The bitrate a screen share in the given codec is configured with.
static unsigned int screenShareBitrate(const Settings &settings, int codec) {
	return static_cast< unsigned int >(codec == VideoBroadcaster::CODEC_H264 ? settings.iScreenShareBitrate
																			 : settings.iScreenShareVp9Bitrate);
}

void MainWindow::configureScreenBroadcaster(const Settings &settings) {
	const int codec            = screenShareCodec(settings);
	const unsigned int bitrate = clampToServerVideoBandwidth(screenShareBitrate(settings, codec));
	m_screenVideoBroadcaster->configure(codec, bitrate, static_cast< unsigned int >(settings.iScreenShareFramerate),
										settings.iVideoTileQuality, settings.iVideoTileSize);
	qInfo("Screen share: %s at %d kbit/s, %d fps",
		  codec == VideoBroadcaster::CODEC_H264 ? "hardware H.264" : "VP9 (software)", static_cast< int >(bitrate),
		  settings.iScreenShareFramerate);
}

void MainWindow::announceVideoResize(VideoBroadcaster *broadcaster, int sourceKind, unsigned int previousID,
									 unsigned int streamID, QSize size) {
	if (!Global::get().sh || !Global::get().sh->isRunning())
		return;
	MumbleProto::VideoState state;
	state.set_stream_id(streamID);
	state.set_active(true);
	state.set_codec(announcedCodec(broadcaster->codec()));
	state.set_source_kind(static_cast< MumbleProto::VideoState_SourceKind >(sourceKind));
	setPrivacySafeSourceName(state);
	state.set_width(static_cast< unsigned int >(size.width()));
	state.set_height(static_cast< unsigned int >(size.height()));
	// Announce the replacement first so viewers can carry their watch choice across.
	Global::get().sh->sendMessage(state);
	MumbleProto::VideoState end;
	end.set_stream_id(previousID);
	end.set_active(false);
	Global::get().sh->sendMessage(end);
}

static void driveShareAction(QAction *action, int mode) {
	if (!action) {
		return;
	}

	const bool share = mode < 0 ? !action->isChecked() : mode > 0;
	if (share != action->isChecked()) {
		// trigger() flips the checked state and emits triggered(checked), which is what a click does. Setting
		// the checked state alone would only repaint the button and never start or stop anything.
		action->trigger();
	}
}

void MainWindow::remoteShareScreen(int mode) {
	driveShareAction(m_shareScreenAction, mode);
}

void MainWindow::remoteShareCamera(int mode) {
	driveShareAction(m_shareCameraAction, mode);
}

void MainWindow::remoteWatchAll(bool watching) {
	if (m_videoGrid) {
		m_videoGrid->setWatchingAll(watching);
	}
}

void MainWindow::setupScreenAwake() {
	m_screenAwake = new ScreenAwake(this);

	// Polled rather than driven from every place a share starts or stops or a stream is watched or not: the
	// screen saver is minutes away, and polling cannot miss one of them.
	auto *timer = new QTimer(this);
	timer->setInterval(2000);
	connect(timer, &QTimer::timeout, this, &MainWindow::updateScreenAwake);
	timer->start();
	updateScreenAwake();

	// Released while the event loop still runs, rather than whenever this window happens to be destroyed.
	connect(qApp, &QCoreApplication::aboutToQuit, this, [this, timer]() {
		timer->stop();
		delete m_screenAwake;
		m_screenAwake = nullptr;
	});
}

void MainWindow::updateScreenAwake() {
	if (!m_screenAwake) {
		return;
	}
	const bool sending = (m_videoBroadcaster && m_videoBroadcaster->isActive())
						 || (m_screenVideoBroadcaster && m_screenVideoBroadcaster->isActive());
	const bool watching = m_videoGrid && !m_videoGrid->watchedStreams().empty();
	m_screenAwake->setInhibited(ScreenAwake::wanted(Global::get().s.iKeepScreenAwake, sending, watching));
}

void MainWindow::setupScreenShare() {
	m_screenVideoBroadcaster = new VideoBroadcaster(this);
	m_screenVideoBroadcaster->setThreadedEncoding(qEnvironmentVariableIsEmpty("MUMBLE_VIDEO_UNTHREADED"));
	m_screenVideoBroadcaster->setNextStreamID(allocateStreamID());
	m_screenVideoBroadcaster->setStreamIDAllocator([this]() { return allocateStreamID(); });
	connect(m_screenVideoBroadcaster, &VideoBroadcaster::streamResized, this,
			[this](unsigned int previousID, unsigned int streamID, QSize size) {
				// Every viewer is about to move from the old id to the new one; see
				// updateScreenShareViewerSounds() for why that must not sound like them leaving and rejoining.
				m_screenShareStreamChangedMsec = QDateTime::currentMSecsSinceEpoch();
				announceVideoResize(m_screenVideoBroadcaster, m_screenSourceKind, previousID, streamID, size);
			});

	m_screenShareViewerSoundTimer = new QTimer(this);
	m_screenShareViewerSoundTimer->setSingleShot(true);
	connect(m_screenShareViewerSoundTimer, &QTimer::timeout, this, &MainWindow::updateScreenShareViewerSounds);

	m_screenAudioBroadcaster = new ScreenAudioBroadcaster(this);

	m_shareScreenAction = new QAction(tr("Share &Screen"), this);
	m_shareScreenAction->setCheckable(true);
	m_shareScreenAction->setStatusTip(tr("Share your screen with this channel"));

	// Off/On icon states, same reasoning as the camera action: a checked toolbar button is too subtle a
	// change on most styles for "your screen is live".
	QIcon screenIcon;
	screenIcon.addFile(QLatin1String("skin:actions/screen-share.svg"), QSize(), QIcon::Normal, QIcon::Off);
	screenIcon.addFile(QLatin1String("skin:actions/screen-share-active.svg"), QSize(), QIcon::Normal, QIcon::On);
	m_shareScreenAction->setIcon(screenIcon);
	m_shareScreenAction->setIconVisibleInMenu(false);

	qmSelf->addAction(m_shareScreenAction);

	// Shown only where something can actually capture. On Linux that means a desktop portal answering
	// ScreenCast on the session bus, or failing that an X11 session the fallback can grab - see
	// toggleScreenShare(). The action is built regardless, so every signal connection below stays
	// unconditional.
#if defined(Q_OS_WIN)
	const bool nativeScreenCaptureAvailable = true;
#else
	bool nativeScreenCaptureAvailable = false;
#	ifdef USE_SCREEN_SHARE_PIPEWIRE
	nativeScreenCaptureAvailable = PipeWireScreenVideoSource::isAvailable();
#	endif
#	ifdef USE_SCREEN_SHARE_X11
	// The fallback counts towards the button being offered at all: on a desktop with no ScreenCast
	// portal it is the only thing that can capture, and hiding the action there is what left XFCE users
	// with no screen sharing and no explanation.
	if (!nativeScreenCaptureAvailable) {
		nativeScreenCaptureAvailable = X11ScreenVideoSource::isAvailable();
	}
#	endif
#endif

	// Says out loud why the action is missing when it is. Silently hiding it is indistinguishable, from
	// the user's side, from a build with no screen sharing compiled in at all.
	if (!nativeScreenCaptureAvailable && qEnvironmentVariableIsEmpty("MUMBLE_MOCK_SCREEN")) {
		qWarning("MainWindow: no screen capture backend is available - no ScreenCast portal answered on "
				 "the session bus (xdg-desktop-portal-gtk does not implement it) and no X11 display can "
				 "be grabbed. Share Screen is hidden.");
	}

	// MUMBLE_MOCK_SCREEN streams a synthetic desktop instead of capturing one - see toggleScreenShare().
	// The action has to be visible for that to be reachable, portal or no portal.
	const bool screenCaptureAvailable =
		nativeScreenCaptureAvailable || !qEnvironmentVariableIsEmpty("MUMBLE_MOCK_SCREEN");

	m_shareScreenAction->setVisible(screenCaptureAvailable);

#ifdef Q_OS_WIN
	// Testing only, gated like MUMBLE_MOCK_SCREEN: renders the share picker off screen, saves both of its
	// tabs as MUMBLE_PICKER_SNAPSHOT-screens.png and -applications.png, and quits.
	if (!qEnvironmentVariableIsEmpty("MUMBLE_PICKER_SNAPSHOT")) {
		const QString base = qEnvironmentVariable("MUMBLE_PICKER_SNAPSHOT");
		QTimer::singleShot(2000, this, [this, base]() {
			auto *picker = new ScreenSharePickerDialog(this);
			picker->setAttribute(Qt::WA_DontShowOnScreen);
			picker->show();
			QTimer::singleShot(3000, picker, [picker, base]() {
				picker->grab().save(base + QLatin1String("-screens.png"));
				picker->findChild< QTabWidget * >()->setCurrentIndex(1);
				QTimer::singleShot(5000, picker, [picker, base]() {
					picker->grab().save(base + QLatin1String("-applications.png"));
					picker->findChild< QTabWidget * >()->setCurrentIndex(2);
					QTimer::singleShot(3000, picker, [picker, base]() {
						picker->grab().save(base + QLatin1String("-region.png"));
						qApp->quit();
					});
				});
			});
		});
	}
#endif

	// Directly after the camera action, so the two toggles that do the same kind of thing sit together.
	const QList< QAction * > toolbarActions = qtIconToolbar->actions();
	const qsizetype afterCamera             = toolbarActions.indexOf(m_shareCameraAction) + 1;
	qtIconToolbar->insertAction(afterCamera > 0 && afterCamera < toolbarActions.size() ? toolbarActions.at(afterCamera)
																					   : nullptr,
								m_shareScreenAction);

	connect(m_shareScreenAction, &QAction::triggered, this, &MainWindow::toggleScreenShare);

	connect(m_screenVideoBroadcaster, &VideoBroadcaster::activeChanged, this, [this](bool active) {
		m_shareScreenAction->setChecked(active);
		if (!active)
			m_screenAwaitingFrame = false;
		refreshShareActions();
	});

	// Disabled until a server says it has video - see setServerSpeaksVideo().
	refreshShareActions();

	connect(m_screenVideoBroadcaster, &VideoBroadcaster::failed, this, [this](const QString &reason) {
		Global::get().l->log(Log::Warning, tr("Screen sharing stopped: %1").arg(reason));

		const bool audioWasActive         = m_screenAudioBroadcaster && m_screenAudioBroadcaster->isActive();
		const std::uint32_t audioStreamID = audioWasActive ? m_screenAudioBroadcaster->streamID() : 0;

		// The share's audio belongs to the share: without its picture it would keep playing to watchers of a
		// stream that no longer exists.
		if (audioWasActive) {
			m_screenAudioBroadcaster->stop();
		}

		// End any stream that was announced before the backend failed.
		if (Global::get().sh && Global::get().sh->isRunning()) {
			MumbleProto::VideoState end;
			end.set_stream_id(m_screenVideoBroadcaster->streamID());
			end.set_active(false);
			Global::get().sh->sendMessage(end);

			if (audioWasActive) {
				MumbleProto::VideoState audioEnd;
				audioEnd.set_stream_id(audioStreamID);
				audioEnd.set_active(false);
				Global::get().sh->sendMessage(audioEnd);
			}
		}
	});

	// Without this the video dock never appears at all when screen-sharing alone: VideoGrid's own preview
	// slots are what fire senderCountChanged and make the dock visible, and nothing else does. Its own
	// reserved cell, separate from the camera's - see the connect() for m_videoBroadcaster above.
	connect(m_screenVideoBroadcaster, &VideoBroadcaster::previewFrame, m_videoGrid, &VideoGrid::setSelfScreenFrame);
#ifdef USE_SCREEN_SHARE_PIPEWIRE
	connect(m_screenVideoBroadcaster, &VideoBroadcaster::previewFrame, this, [this](const QImage &frame) {
		if (!m_screenAwaitingFrame || !Global::get().sh || !Global::get().sh->isRunning())
			return;
		m_screenAwaitingFrame = false;
		// Audio first, for the reason given where the Windows path does the same.
		const auto sourceKind = static_cast< MumbleProto::VideoState_SourceKind >(m_screenSourceKind);
		startScreenShareAudio(sourceKind);
		MumbleProto::VideoState state;
		state.set_stream_id(m_screenVideoBroadcaster->streamID());
		state.set_active(true);
		state.set_codec(announcedCodec(m_screenVideoBroadcaster->codec()));
		state.set_source_kind(sourceKind);
		setPrivacySafeSourceName(state);
		state.set_width(static_cast< unsigned int >(frame.width()));
		state.set_height(static_cast< unsigned int >(frame.height()));
		Global::get().sh->sendMessage(state);
	});
#endif


	connect(m_screenVideoBroadcaster, &VideoBroadcaster::activeChanged, m_videoGrid, [this](bool active) {
		if (!active) {
			m_videoGrid->clearSelfScreenFrame();
		}
		refreshOwnViewers();
	});

	connect(m_screenVideoBroadcaster, &VideoBroadcaster::unitReady, this,
			[](const Mumble::Protocol::VideoUnitHeader &header, const QByteArray &payload) {
				if (Global::get().sh) {
					Global::get().sh->sendVideoUnit(header, payload);
				}
			});

	connect(m_screenAudioBroadcaster, &ScreenAudioBroadcaster::failed, this, [this](const QString &reason) {
		Global::get().l->log(Log::Warning, tr("Screen-share audio stopped: %1").arg(reason));

		if (Global::get().sh && Global::get().sh->isRunning()) {
			MumbleProto::VideoState end;
			end.set_stream_id(m_screenAudioBroadcaster->streamID());
			end.set_active(false);
			Global::get().sh->sendMessage(end);
		}
	});

	connect(m_screenAudioBroadcaster, &ScreenAudioBroadcaster::unitReady, this,
			[](const Mumble::Protocol::VideoUnitHeader &header, const QByteArray &payload) {
				if (Global::get().sh) {
					Global::get().sh->sendVideoUnit(header, payload);
				}
			});

	// Received screen-share audio - VideoStreamDispatcher is constructed in setupVideoGrid(), which runs
	// before this in setupGui(), so it already exists here.
	if (m_videoStreamDispatcher) {
		connect(m_videoStreamDispatcher, &VideoStreamDispatcher::opusUnitReceived, this,
				&MainWindow::onScreenShareOpusUnitReceived);
	}
}

void MainWindow::toggleCameraShare(bool share) {
	if (!m_videoBroadcaster || !Global::get().sh || !Global::get().sh->isRunning()) {
		// Stopping must work while disconnected too: a share kept alive for an automatic reconnect would
		// otherwise quietly come back after the user had turned it off.
		if (!share && m_videoBroadcaster) {
			m_videoBroadcaster->stop();
		}

		if (m_shareCameraAction) {
			m_shareCameraAction->setChecked(false);
		}

		return;
	}

	if (!share) {
		m_videoBroadcaster->stop();

		// Announced before anything else, so receivers tear the picture down rather than leaving the last
		// frame on screen.
		MumbleProto::VideoState mpvs;
		mpvs.set_stream_id(m_videoBroadcaster->streamID());
		mpvs.set_active(false);
		Global::get().sh->sendMessage(mpvs);

		return;
	}

	// The action is disabled on a server without video, but a remote request (remoteShareCamera()) can
	// still get here.
	if (!m_serverSpeaksVideo) {
		Global::get().l->log(Log::Warning, tr("This server does not support video."));
		m_shareCameraAction->setChecked(false);

		return;
	}

	// Honour the configured camera, falling back to the platform default if it has been unplugged since.
	const Settings &settings = Global::get().s;

	QCameraDevice camera;

	for (const QCameraDevice &candidate : CameraVideoSource::availableCameras()) {
		if (QString::fromUtf8(candidate.id()) == settings.qsVideoDevice) {
			camera = candidate;
			break;
		}
	}

	if (camera.isNull()) {
		camera = CameraVideoSource::defaultCamera();
	}

	const bool forceMockCamera = !qEnvironmentVariableIsEmpty("MUMBLE_MOCK_CAMERA");
	const bool mockCameraFallback =
		camera.isNull() && !qEnvironmentVariableIsEmpty("MUMBLE_MOCK_CAMERA_FALLBACK");
	const bool useMockCamera = forceMockCamera || mockCameraFallback;

	if (camera.isNull() && !useMockCamera) {
		Global::get().l->log(Log::Warning, tr("No camera is available."));
		m_shareCameraAction->setChecked(false);

		return;
	}

	// Always VP8: Settings::videoCodec may still say tiled from an earlier version, which cost a camera
	// several times the bandwidth.
	m_videoBroadcaster->configure(
		VideoBroadcaster::CODEC_VP8, clampToServerVideoBandwidth(static_cast< unsigned int >(settings.iVideoBitrate)),
		static_cast< unsigned int >(settings.iVideoFramerate), settings.iVideoTileQuality, settings.iVideoTileSize);

	std::unique_ptr< VideoSource > source;
	if (useMockCamera) {
		// Software frames for headless / battle hosts with no V4L2 device. Gated by env so
		// production never silently substitutes a fake camera.
		auto mock = std::make_unique< SyntheticVideoSource >(640, 360);
		const int intervalMs =
			settings.iVideoFramerate > 0 ? std::max(1, 1000 / settings.iVideoFramerate) : 66;
		mock->setInterval(intervalMs);
		source = std::move(mock);
	} else {
		source = std::make_unique< CameraVideoSource >(camera);
	}

	if (!m_videoBroadcaster->start(std::move(source))) {
		Global::get().l->log(Log::Warning, tr("Could not start the camera."));
		m_shareCameraAction->setChecked(false);

		return;
	}

	// The announcement is what lets other clients subscribe; without it the server has no stream to route
	// and the fragments would be dropped.
	MumbleProto::VideoState mpvs;
	mpvs.set_stream_id(m_videoBroadcaster->streamID());
	mpvs.set_active(true);
	mpvs.set_codec(announcedCodec(m_videoBroadcaster->codec()));
	mpvs.set_width(static_cast< unsigned int >(settings.iVideoWidth));
	mpvs.set_height(static_cast< unsigned int >(settings.iVideoHeight));
	mpvs.set_max_framerate(static_cast< unsigned int >(settings.iVideoFramerate));
	mpvs.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
	setPrivacySafeSourceName(mpvs);

	Global::get().sh->sendMessage(mpvs);

	m_cameraShareSettings = CameraShareSettings::from(settings);

	Global::get().l->log(Log::Information,
						 tr("Sharing camera: %1").arg(m_videoBroadcaster->describe().toHtmlEscaped()));
}

MainWindow::CameraShareSettings MainWindow::CameraShareSettings::from(const Settings &settings) {
	CameraShareSettings result;
	result.device    = settings.qsVideoDevice;
	result.width     = settings.iVideoWidth;
	result.height    = settings.iVideoHeight;
	result.framerate = settings.iVideoFramerate;
	result.bitrate   = settings.iVideoBitrate;

	return result;
}

void MainWindow::applyCameraSettings() {
	// Not while waiting to reconnect: starting again needs the server, and stopping alone would turn off a
	// camera the user left on.
	if (!m_videoBroadcaster || !m_videoBroadcaster->isActive() || !Global::get().sh || !Global::get().sh->isRunning()
		|| CameraShareSettings::from(Global::get().s) == m_cameraShareSettings) {
		return;
	}

	// Stopped and started again exactly as turning the camera off and on does, which is what people had
	// to do by hand: the new camera is a new stream, announced as one, and viewers who were watching the
	// old one carry on watching the new one (VideoGrid's resume-watching window for a restarted share).
	Global::get().l->log(Log::Information, tr("Camera settings changed, restarting the camera."));

	toggleCameraShare(false);
	toggleCameraShare(true);
}

void MainWindow::toggleScreenShare(bool share) {
	if (!m_screenVideoBroadcaster || !Global::get().sh || !Global::get().sh->isRunning()) {
		// See toggleCameraShare(): stopping has to work while waiting to reconnect.
		if (!share && m_screenVideoBroadcaster) {
			m_screenVideoBroadcaster->stop();
			if (m_screenAudioBroadcaster) {
				m_screenAudioBroadcaster->stop();
			}
		}

		if (m_shareScreenAction) {
			m_shareScreenAction->setChecked(false);
		}

		return;
	}

	if (!share) {
		const bool audioWasActive         = m_screenAudioBroadcaster && m_screenAudioBroadcaster->isActive();
		const std::uint32_t audioStreamID = audioWasActive ? m_screenAudioBroadcaster->streamID() : 0;

		m_screenVideoBroadcaster->stop();

		// Announced before anything else, so receivers tear the picture down rather than leaving the last
		// frame on screen.
		MumbleProto::VideoState videoEnd;
		videoEnd.set_stream_id(m_screenVideoBroadcaster->streamID());
		videoEnd.set_active(false);
		Global::get().sh->sendMessage(videoEnd);

		if (audioWasActive) {
			m_screenAudioBroadcaster->stop();

			MumbleProto::VideoState audioEnd;
			audioEnd.set_stream_id(audioStreamID);
			audioEnd.set_active(false);
			Global::get().sh->sendMessage(audioEnd);
		}

		return;
	}

	// See toggleCameraShare().
	if (!m_serverSpeaksVideo) {
		Global::get().l->log(Log::Warning, tr("This server does not support video."));
		m_shareScreenAction->setChecked(false);

		return;
	}

	// A synthetic desktop in place of a captured one, for hosts that have nothing to capture: a headless
	// battle box, a container, CI. Gated by env exactly like MUMBLE_MOCK_CAMERA so production never
	// silently shares a fake screen. MUMBLE_MOCK_SCREEN_SIZE=WxH overrides the default 1920x1080.
	if (!qEnvironmentVariableIsEmpty("MUMBLE_MOCK_SCREEN")) {
		const Settings &mockSettings = Global::get().s;

		int mockWidth  = 1920;
		int mockHeight = 1080;
		const QStringList size = qEnvironmentVariable("MUMBLE_MOCK_SCREEN_SIZE").split(QLatin1Char('x'));
		if (size.size() == 2) {
			const int w = size.at(0).toInt();
			const int h = size.at(1).toInt();
			if (w >= 64 && h >= 64 && w <= 7680 && h <= 4320) {
				mockWidth  = w;
				mockHeight = h;
			}
		}

		// The same codec choice and settings as a real share (see configureScreenBroadcaster()), so a headless
		// rig exercises whichever codec a real share on this machine would use.
		configureScreenBroadcaster(mockSettings);
		m_screenVideoBroadcaster->setNextStreamID(allocateStreamID());

		auto mock = std::make_unique< SyntheticVideoSource >(mockWidth, mockHeight);
		// MUMBLE_MOCK_SCREEN=motion: film-like footage, where every pixel changes every frame - the case the
		// codec choice is about. Anything else: a mostly still desktop.
		const bool motion = qEnvironmentVariable("MUMBLE_MOCK_SCREEN") == QLatin1String("motion");
		mock->setScreenLike(!motion);
		mock->setFilmLike(motion);
		mock->setInterval(
			mockSettings.iScreenShareFramerate > 0 ? std::max(1, 1000 / mockSettings.iScreenShareFramerate) : 66);

		const QString description = mock->describe();

		if (!m_screenVideoBroadcaster->start(std::move(mock))) {
			Global::get().l->log(Log::Warning, tr("Could not start the mock screen."));
			m_shareScreenAction->setChecked(false);

			return;
		}

		// Announced immediately, like the camera: there is no picker to wait on, and frames start on
		// the next timer tick.
		m_screenAwaitingFrame = false;
		m_screenSourceKind    = MumbleProto::VideoState_SourceKind_Display;
		// No picker here: all system audio, as a real share's default - or, for testing the picker's "audio
		// from" choice, only the application MUMBLE_MOCK_SCREEN_AUDIO_APP names.
		m_shareAudioWanted          = true;
		m_shareAudioApplicationKey  = qEnvironmentVariable("MUMBLE_MOCK_SCREEN_AUDIO_APP");
		m_shareAudioApplicationName = m_shareAudioApplicationKey;

		// Real system audio even with a synthetic picture: that is what lets a headless rig verify share
		// audio end to end. Audio first, for the reason given on the Windows path below.
		startScreenShareAudio(MumbleProto::VideoState_SourceKind_Display);

		MumbleProto::VideoState state;
		state.set_stream_id(m_screenVideoBroadcaster->streamID());
		state.set_active(true);
		state.set_codec(announcedCodec(m_screenVideoBroadcaster->codec()));
		state.set_source_kind(MumbleProto::VideoState_SourceKind_Display);
		setPrivacySafeSourceName(state);
		state.set_width(static_cast< unsigned int >(mockWidth));
		state.set_height(static_cast< unsigned int >(mockHeight));
		state.set_max_framerate(static_cast< unsigned int >(mockSettings.iScreenShareFramerate));
		Global::get().sh->sendMessage(state);

		Global::get().l->log(Log::Information, tr("Sharing screen: %1").arg(description.toHtmlEscaped()));

		return;
	}

#ifndef Q_OS_WIN
#	ifdef USE_SCREEN_SHARE_PIPEWIRE
	// The portal whenever it answers. The X11 grab is only for an X11 session where it does not - see
	// X11ScreenVideoSource for why it never stands in for the portal on Wayland.
	const bool portalAvailable = PipeWireScreenVideoSource::isAvailable();
#		ifdef USE_SCREEN_SHARE_X11
	const bool directCapture = !portalAvailable && X11ScreenVideoSource::isAvailable();
#		else
	const bool directCapture = false;
#		endif

	if (!portalAvailable && !directCapture) {
		Global::get().l->log(Log::Warning, tr("No screen capture backend is available."));
		m_shareScreenAction->setChecked(false);

		return;
	}

	// Our picker first, with the same choices as on Windows; then the desktop's own, for which screen or
	// window - only it may show them. See LinuxSharePickerDialog. Without the portal there is no desktop
	// picker, and ours asks which screen itself.
	LinuxSharePickerDialog picker(this, directCapture);

	if (picker.exec() != QDialog::Accepted) {
		m_shareScreenAction->setChecked(false);

		return;
	}

	std::unique_ptr< VideoSource > screenSource;

#		ifdef USE_SCREEN_SHARE_X11
	if (directCapture) {
		QScreen *chosen = picker.captureScreen();

		if (!chosen) {
			Global::get().l->log(Log::Warning, tr("No screen to share."));
			m_shareScreenAction->setChecked(false);

			return;
		}

		// Qt reports screen geometry in device-independent pixels; the X grab wants X pixels. They are
		// the same thing on an unscaled X11 session, which is the overwhelmingly common case, and this
		// keeps a scaled one from capturing a quarter of the screen.
		const qreal ratio   = chosen->devicePixelRatio();
		const QRect logical = chosen->geometry();
		QRect region(qRound(logical.x() * ratio), qRound(logical.y() * ratio), qRound(logical.width() * ratio),
					 qRound(logical.height() * ratio));

		QString sourceName = chosen->name().isEmpty() ? tr("Screen") : chosen->name();

		if (picker.regionRequested()) {
			// Asked for after the picker has closed, so the dialog is not sitting over the screen being
			// drawn on.
			const QRect selection = RegionSelectOverlay::selectOn(chosen, this);

			if (selection.isNull()) {
				// Escape, or a click that was not a drag.
				m_shareScreenAction->setChecked(false);

				return;
			}

			// X11ScreenVideoSource grabs whatever rectangle it is given, so a region needs no cropping
			// on this path at all - X copies only those pixels out of the root window, which is less
			// work than grabbing the screen and throwing most of it away. The selection is relative to
			// the screen; the grab is relative to the root window, hence the offset.
			region = QRect(region.x() + selection.x(), region.y() + selection.y(), selection.width(),
						   selection.height());

			sourceName = tr("%1 (region)").arg(sourceName);
		}

		const int framerate = Global::get().s.iScreenShareFramerate;

		screenSource = std::make_unique< X11ScreenVideoSource >(
			region, tr("%1 (X11)").arg(sourceName), framerate > 0 ? std::max(1, 1000 / framerate) : 66);
	}
#		endif

	if (!screenSource) {
		screenSource = std::make_unique< PipeWireScreenVideoSource >(picker.sourceType(), picker.showCursor());
	}

	m_shareAudioWanted          = picker.includeAudio();
	m_shareAudioApplicationKey  = picker.audioApplicationKey();
	m_shareAudioApplicationName = picker.audioApplicationName();
	m_screenSourceKind          = picker.sourceType() == PortalScreenCast::SourceType::Window
							 ? MumbleProto::VideoState_SourceKind_Window
							 : MumbleProto::VideoState_SourceKind_Display;

	configureScreenBroadcaster(Global::get().s);
	m_screenVideoBroadcaster->setNextStreamID(allocateStreamID());

	if (!m_screenVideoBroadcaster->start(std::move(screenSource))) {
		Global::get().l->log(Log::Warning, tr("Could not start screen capture."));
		m_shareScreenAction->setChecked(false);

		return;
	}

	// Wait for actual capture before announcing. The portal picker can remain open
	// beyond the server's silence timeout; advertising while waiting would expire
	// the stream before the user ever chooses a source.
	m_screenAwaitingFrame = true;

	// The dock only appears when the grid has something to show, and the first real frame is gated on
	// the user answering the portal's dialog - which can sit open for as long as they like. Until then
	// this placeholder is the something: the panel opens immediately, reads as "starting", and the
	// first preview frame simply paints over it. On refusal the failure path clears it.
	if (m_videoGrid) {
		QImage pending(640, 360, QImage::Format_RGB32);
		pending.fill(QColor(24, 24, 24));

		QPainter pendingPainter(&pending);
		pendingPainter.setPen(Qt::white);
		pendingPainter.drawText(pending.rect(), Qt::AlignCenter, tr("Waiting for the screen picker…"));
		pendingPainter.end();

		m_videoGrid->setSelfScreenFrame(pending);
	}

	// A window's title, which is whatever the program - or the web page - showing it says; the log is rich text.
	Global::get().l->log(Log::Information,
						 tr("Sharing screen: %1").arg(m_screenVideoBroadcaster->describe().toHtmlEscaped()));

	return;
#	else
	// Nothing captures a screen in this build. Reported rather than silently ignored, so the button
	// does not look broken - though setupScreenShare hides it in this case anyway.
	Global::get().l->log(Log::Warning, tr("This build cannot share the screen."));
	m_shareScreenAction->setChecked(false);

	return;
#	endif
#else
	// Unlike the camera, there is no sensible default to fall back to - Discord always asks too.
	ScreenSharePickerDialog picker(this);

	if (picker.exec() != QDialog::Accepted) {
		m_shareScreenAction->setChecked(false);

		return;
	}

	const ScreenShareTargetKind targetKind = picker.targetKind();

	configureScreenBroadcaster(Global::get().s);
	m_screenVideoBroadcaster->setNextStreamID(allocateStreamID());

	MumbleProto::VideoState_SourceKind sourceKind = MumbleProto::VideoState_SourceKind_Display;
	m_screenSourceKind                            = sourceKind;

	// Only set when targetKind == Window: the owning process of the shared window, needed if the user
	// also asked to scope audio to just that application rather than all system sound.
	unsigned long windowOwnerProcessId = 0;

	if (targetKind == ScreenShareTargetKind::Window) {
		const WgcWindowVideoSource::WindowInfo window = picker.chosenWindow();

		if (!window.handle) {
			Global::get().l->log(Log::Warning, tr("No window was chosen."));
			m_shareScreenAction->setChecked(false);

			return;
		}

		DWORD ownerProcessId = 0;
		GetWindowThreadProcessId(window.handle, &ownerProcessId);
		windowOwnerProcessId = ownerProcessId;

		sourceKind         = MumbleProto::VideoState_SourceKind_Window;
		m_screenSourceKind = sourceKind;

		if (!m_screenVideoBroadcaster->start(std::make_unique< WgcWindowVideoSource >(window, picker.showCursor()))) {
			Global::get().l->log(Log::Warning, tr("Could not start capturing this window."));
			m_shareScreenAction->setChecked(false);

			return;
		}
	} else if (targetKind == ScreenShareTargetKind::Region) {
		const DxgiDisplayVideoSource::DisplayInfo display = picker.chosenDisplay();

		if (display.deviceName.isEmpty()) {
			Global::get().l->log(Log::Warning, tr("No display was chosen."));
			m_shareScreenAction->setChecked(false);

			return;
		}

		// Matched by the rectangle each reports, not by name. The two name the same monitor entirely
		// differently: Qt gives the model out of its EDID, such as "DELL S2725QS (1)", while DXGI gives
		// the GDI device name Windows itself uses for that output, such as DISPLAY3. Comparing those
		// never succeeds, and quietly falling through to the primary screen is what put the selection
		// overlay on the wrong monitor.
		QScreen *screen = nullptr;

		for (QScreen *candidate : QGuiApplication::screens()) {
			if (candidate && candidate->geometry() == display.geometry) {
				screen = candidate;

				break;
			}
		}

		// A scaled monitor. Qt keeps such a screen's top-left corner where Windows puts it, in real pixels, but
		// gives its size in device-independent pixels, where DXGI gives both in real ones; so the two agree on
		// the corner and on the size once Qt's is scaled back up. Without this a scaled monitor that was not
		// the primary one fell through to the primary: the selection was drawn on one monitor and the same
		// rectangle cropped out of another.
		if (!screen) {
			for (QScreen *candidate : QGuiApplication::screens()) {
				if (!candidate || candidate->geometry().topLeft() != display.geometry.topLeft()) {
					continue;
				}

				const qreal ratio = candidate->devicePixelRatio();
				const int width   = qRound(candidate->geometry().width() * ratio);
				const int height  = qRound(candidate->geometry().height() * ratio);

				if (qAbs(width - display.geometry.width()) <= 1 && qAbs(height - display.geometry.height()) <= 1) {
					screen = candidate;

					break;
				}
			}
		}

		if (!screen) {
			// Qt's rectangle for this monitor matches DXGI's neither as it is nor scaled. Said out loud rather
			// than guessed at, because guessing is what this replaced - and with several identical monitors
			// there is nothing left to tell them apart by.
			screen = QGuiApplication::primaryScreen();

			Global::get().l->log(Log::Warning,
								 tr("Could not tell which monitor \"%1\" is - using the primary one.")
									 .arg(display.friendlyName.toHtmlEscaped()));
		}

		// Asked for once the picker has closed, so the dialog is not sitting over the screen being drawn
		// on - what the user sees dimmed is then exactly what they can select from.
		const QRect region = RegionSelectOverlay::selectOn(screen, this);

		if (region.isNull()) {
			// Escape, or a click that was not a drag. Not an error: they changed their mind.
			m_shareScreenAction->setChecked(false);

			return;
		}

		auto cropped = std::make_unique< CroppedVideoSource >(
			std::make_unique< DxgiDisplayVideoSource >(display, picker.showCursor()), region);

		if (!m_screenVideoBroadcaster->start(std::move(cropped))) {
			Global::get().l->log(Log::Warning, tr("Could not start capturing this region."));
			m_shareScreenAction->setChecked(false);

			return;
		}
	} else if (targetKind == ScreenShareTargetKind::Display) {
		const DxgiDisplayVideoSource::DisplayInfo display = picker.chosenDisplay();

		if (display.deviceName.isEmpty()) {
			Global::get().l->log(Log::Warning, tr("No display was chosen."));
			m_shareScreenAction->setChecked(false);

			return;
		}

		if (!m_screenVideoBroadcaster->start(
				std::make_unique< DxgiDisplayVideoSource >(display, picker.showCursor()))) {
			Global::get().l->log(Log::Warning, tr("Could not start capturing this display."));
			m_shareScreenAction->setChecked(false);

			return;
		}
	} else {
		m_shareScreenAction->setChecked(false);

		return;
	}

	// Audio is started and announced BEFORE the video stream, deliberately. A v1.7.1 client keeps one
	// surface per sender and lets a later announcement replace an earlier one; it does not understand
	// OpusAudio (codec 5 resolves to CODEC_UNKNOWN there). Announced audio-first, the old client's
	// surface ends up holding the video stream and the share stays watchable; the other order leaves
	// it holding an undecodable stream and the picture goes dark for every un-upgraded viewer.
	if (picker.includeAudio() && m_screenAudioBroadcaster) {
		m_screenAudioBroadcaster->configure(96);

		const std::uint32_t audioStreamID = allocateStreamID();

		// windowAudioOnly() is only ever true when a window (not a display) was chosen - the picker
		// disables that checkbox otherwise - so this branch is safe without re-checking targetKind.
		std::unique_ptr< AudioLoopbackSource > audioSource;

		if (picker.windowAudioOnly()) {
			audioSource = std::make_unique< WasapiProcessLoopbackSource >(windowOwnerProcessId,
																		  m_screenVideoBroadcaster->describe());
		} else {
			// Whole-system audio, but with our own process tree excluded: a plain default-device loopback
			// would also capture the other Mumble users' voices coming out of the same speakers and send
			// them straight back into the share - an echo of everyone to everyone. Excluding this process
			// captures what the user is actually playing (game, video, music) and nothing Mumble itself
			// is outputting.
			audioSource = std::make_unique< WasapiProcessLoopbackSource >(
				static_cast< unsigned long >(GetCurrentProcessId()), QString(), /* excludeTargetTree */ true);
		}

		if (m_screenAudioBroadcaster->start(std::move(audioSource), audioStreamID)) {
			MumbleProto::VideoState audioState;
			audioState.set_stream_id(audioStreamID);
			audioState.set_active(true);
			audioState.set_codec(MumbleProto::VideoState_Codec_OpusAudio);
			audioState.set_source_kind(sourceKind);
			setPrivacySafeSourceName(audioState);

			Global::get().sh->sendMessage(audioState);
		} else {
			// The picture keeps going without it - a screen share that silently failed to start at all
			// would be a worse outcome than one missing audio.
			Global::get().l->log(Log::Warning, tr("Could not capture system audio; sharing the screen without it."));
		}
	}

	MumbleProto::VideoState videoState;
	videoState.set_stream_id(m_screenVideoBroadcaster->streamID());
	videoState.set_active(true);
	videoState.set_codec(announcedCodec(m_screenVideoBroadcaster->codec()));
	videoState.set_source_kind(sourceKind);
	setPrivacySafeSourceName(videoState);

	Global::get().sh->sendMessage(videoState);

	// A window's title, which is whatever the program - or the web page - showing it says; the log is rich text.
	Global::get().l->log(Log::Information,
						 tr("Sharing screen: %1").arg(m_screenVideoBroadcaster->describe().toHtmlEscaped()));
#endif
}

void MainWindow::onScreenShareOpusUnitReceived(unsigned int senderSession, unsigned int streamID, quint64 sequence,
											   const QByteArray &opusPacket) {
	// No output while audio restarts (Settings, the Audio Wizard): the packet is dropped, and the first one
	// after the restart starts a new buffer in the new output.
	if (auto ao = Global::get().ao) {
		ClientUser *sender = ClientUser::get(senderSession);

		if (!sender) {
			qWarning("MainWindow: screen-share audio unit for unknown session %u, dropped", senderSession);

			return;
		}

		// Only decode audio for a stream this client actually subscribed to. The server is supposed to
		// forward screen-share audio to subscribers alone, but that is the server's word for it; gating
		// here on the client's own subscription set means a malicious or buggy server cannot make this
		// client spin up an Opus decoder (and the resample buffers behind it) for a stream the user never
		// chose to hear, nor exhaust memory by walking stream_id, since the number of live decoders is then
		// bounded by the handful of streams the user is actually watching. A unit that arrives just after
		// the user stopped watching - erased from the set in syncScreenShareAudioSubscription() - is
		// dropped here too, which is exactly what stopping watching should do.
		const std::uint64_t subscriptionKey = screenShareAudioKey(senderSession, streamID);
		if (m_subscribedScreenAudio.find(subscriptionKey) == m_subscribedScreenAudio.end()) {
			return;
		}

		const auto volume = m_screenShareVolumes.find(senderSession);
		const float multiplier =
			volume != m_screenShareVolumes.end() ? volume->second : AudioOutputScreenShare::DEFAULT_VOLUME;

		// Diagnostic only: this path has never been confirmed to actually produce audible sound on a real
		// machine - see WasapiProcessLoopbackSource's own diagnostic logging on the sending end. Reaching
		// this line at all means an Opus unit made it all the way from the sender's capture device, through
		// the network, to this client - if screen-share audio is reported silent again with this line
		// present in the log, the problem is downstream of here: getMixerFreq(), addScreenShareUnit(), the
		// mixer's local-mute gate, or the buffer's own decode/resample path, not capture or transport.
		// Logged again whenever the buffer has to be created again, after an audio restart for instance.
		if (ao->addScreenShareUnit(sender, streamID, sequence, opusPacket, multiplier)) {
			qWarning("MainWindow: first screen-share audio unit received (session %u, stream %u, mixer %u Hz)",
					 senderSession, streamID, ao->getMixerFreq());
		}
	}
}

void MainWindow::startScreenShareAudio(int sourceKind) {
#ifdef USE_PULSEAUDIO
	if (!m_screenAudioBroadcaster || !m_shareAudioWanted || !PulseLoopbackSource::isAvailable() || !Global::get().sh
		|| !Global::get().sh->isRunning()) {
		return;
	}

	m_screenAudioBroadcaster->configure(96);
	const std::uint32_t audioStreamID = allocateStreamID();

	auto audioSource = std::make_unique< PulseLoopbackSource >();
	audioSource->setOnlyApplication(m_shareAudioApplicationKey, m_shareAudioApplicationName);

	if (!m_screenAudioBroadcaster->start(std::move(audioSource), audioStreamID)) {
		// The picture goes ahead without it, as on Windows.
		Global::get().l->log(Log::Warning, tr("Could not capture system audio; sharing the screen without it."));
		return;
	}

	MumbleProto::VideoState audioState;
	audioState.set_stream_id(audioStreamID);
	audioState.set_active(true);
	audioState.set_codec(MumbleProto::VideoState_Codec_OpusAudio);
	audioState.set_source_kind(static_cast< MumbleProto::VideoState_SourceKind >(sourceKind));
	setPrivacySafeSourceName(audioState);

	Global::get().sh->sendMessage(audioState);
#else
	Q_UNUSED(sourceKind);
#endif
}

void MainWindow::syncScreenShareAudioSubscription(unsigned int senderSession) {
	if (!m_videoGrid || !m_videoStreamDispatcher || !Global::get().sh) {
		return;
	}

	// As in Discord: a share's sound is heard by the people watching that share, not by everyone in the
	// channel. Re-sent on every change rather than tracked - subscribing is idempotent on the server, and
	// this only runs when someone starts or stops watching, or a share's audio starts.
	const bool wanted = m_videoGrid->isWatchingScreenOf(senderSession);

	for (const unsigned int streamID : m_videoStreamDispatcher->audioStreamsOf(senderSession)) {
		const std::uint64_t key = screenShareAudioKey(senderSession, streamID);

		if (wanted == (m_subscribedScreenAudio.find(key) != m_subscribedScreenAudio.end())) {
			continue;
		}

		MumbleProto::VideoSubscribe mpvs;
		mpvs.set_session(senderSession);
		mpvs.set_stream_id(streamID);
		mpvs.set_subscribe(wanted);

		Global::get().sh->sendMessage(mpvs);

		if (wanted) {
			m_subscribedScreenAudio[key] = true;
		} else {
			m_subscribedScreenAudio.erase(key);
			++m_pendingScreenAudioUnsubscribes[key];
			// Whatever is still queued would otherwise keep playing for a moment after the user stopped
			// watching.
			removeScreenShareAudioBuffer(senderSession, streamID);
		}
	}
}

void MainWindow::forgetScreenAudioSubscription(unsigned int senderSession, std::optional< unsigned int > streamID) {
	const auto matches = [&](std::uint64_t key) {
		return streamID ? key == screenShareAudioKey(senderSession, *streamID) : (key >> 32) == senderSession;
	};

	for (auto it = m_subscribedScreenAudio.begin(); it != m_subscribedScreenAudio.end();) {
		it = matches(it->first) ? m_subscribedScreenAudio.erase(it) : std::next(it);
	}
	for (auto it = m_pendingScreenAudioUnsubscribes.begin(); it != m_pendingScreenAudioUnsubscribes.end();) {
		it = matches(it->first) ? m_pendingScreenAudioUnsubscribes.erase(it) : std::next(it);
	}
}

void MainWindow::removeScreenShareAudioBuffer(unsigned int senderSession, unsigned int streamID) {
	// A sender who is no longer known has already had every buffer removed with them (AudioOutput::removeUser).
	const ClientUser *sender = ClientUser::get(senderSession);

	if (auto ao = Global::get().ao; ao && sender) {
		ao->removeScreenShare(sender, streamID);
	}
}

void MainWindow::removeScreenShareAudioBuffersForSender(unsigned int senderSession) {
	forgetScreenAudioSubscription(senderSession, std::nullopt);
	m_screenShareVolumes.erase(senderSession);

	for (auto it = m_lastKeyframeRequestMsec.begin(); it != m_lastKeyframeRequestMsec.end();) {
		it = ((it->first >> 32) == senderSession) ? m_lastKeyframeRequestMsec.erase(it) : std::next(it);
	}

	const ClientUser *sender = ClientUser::get(senderSession);

	if (auto ao = Global::get().ao; ao && sender) {
		ao->removeScreenShares(sender);
	}
}

void MainWindow::pruneDepartedVideoSenders() {
	if (!m_videoGrid || !Global::get().sh || Global::get().uiSession == 0) {
		// Not connected, or not far enough into a connection to have a user list worth judging anything
		// against. Deliberately not treated as "everyone has departed": a disconnect tears the grid down
		// through its own path, and clearing it from here on a half-established connection would fight
		// that rather than help it.
		return;
	}

	for (unsigned int senderSession : m_videoGrid->senderSessions()) {
		if (ClientUser::get(senderSession)) {
			continue;
		}

		// No user with this session is on the server any more, so nothing will ever arrive for this tile
		// again and no per-stream end message is coming either - the sender is not there to send one.
		//
		// msgUserRemove() already does exactly this cleanup the moment the server says someone left, and
		// in the ordinary case gets there first. This is for when that message never arrives or never
		// helped: the server only notices a client that crashed rather than quitting once its own
		// connection timeout expires, a stream can be announced by someone already on their way out, and
		// an unwatched tile is unsubscribed - so it receives nothing by design and no silence-based
		// watchdog (see VideoGrid::checkForStaleStreams) can be allowed to judge it. Presence is the one
		// signal that answers this for every one of those cases, and it is authoritative.
		qWarning("Video: session %u is gone from the server, dropping its tiles", senderSession);

		m_videoGrid->removeSender(senderSession);

		if (m_videoStreamDispatcher) {
			m_videoStreamDispatcher->removeSender(senderSession);
		}

		if (Global::get().sh) {
			Global::get().sh->removeVideoSender(senderSession);
		}

		removeScreenShareAudioBuffersForSender(senderSession);
	}

	// Viewers who have left, likewise.
	refreshOwnViewers();
}

void MainWindow::setScreenShareVolumeForSender(unsigned int senderSession, float multiplier) {
	m_screenShareVolumes[senderSession] = multiplier;

	// A sender only ever holds one screen-share audio stream at a time - screen sharing is one share at
	// a time per the picker's own design - so applying it to every stream of the sender, rather than
	// needing the exact stream id VideoGrid's slider does not itself know, is correct here, not just
	// convenient.
	const ClientUser *sender = ClientUser::get(senderSession);

	if (auto ao = Global::get().ao; ao && sender) {
		ao->setScreenShareVolume(sender, multiplier);
	}
}

void MainWindow::sendWatchReport(unsigned int senderSession, unsigned int streamID, bool watching) {
	const std::uint64_t key = screenShareAudioKey(senderSession, streamID);

	if (watching) {
		m_reportedWatching.insert(key);
	} else {
		m_reportedWatching.erase(key);
	}

	if (!Global::get().sh || !Global::get().sh->isRunning() || !ClientUser::get(senderSession)) {
		return;
	}

	// Version, stream, watching, volume: "1 <stream id> <0|1> <percent, or -1 for a camera>".
	const int volume = m_videoGrid->isScreenStream(senderSession, streamID)
						   ? m_videoGrid->shareVolumePercent(senderSession)
						   : -1;
	const QByteArray data =
		QStringLiteral("1 %1 %2 %3").arg(streamID).arg(watching ? 1 : 0).arg(volume).toUtf8();

	MumbleProto::PluginDataTransmission mpdt;
	mpdt.set_sendersession(Global::get().uiSession);
	mpdt.add_receiversessions(senderSession);
	mpdt.set_data(data.constData(), static_cast< std::size_t >(data.size()));
	mpdt.set_dataid(WATCH_REPORT_DATA_ID);

	Global::get().sh->sendMessage(mpdt);
}

void MainWindow::stopReportingWatching(unsigned int senderSession, unsigned int streamID) {
	if (m_reportedWatching.count(screenShareAudioKey(senderSession, streamID)) > 0) {
		sendWatchReport(senderSession, streamID, false);
	}
}

bool MainWindow::handleWatchReport(unsigned int viewerSession, const std::string &dataID, const std::string &data) {
	if (dataID != WATCH_REPORT_DATA_ID) {
		return false;
	}

	const QStringList fields = QString::fromUtf8(data.data(), static_cast< int >(data.size())).split(QLatin1Char(' '));
	bool ok[3]               = { false, false, false };

	if (fields.size() < 4 || fields[0] != QLatin1String("1")) {
		return true;
	}

	const unsigned int streamID = fields[1].toUInt(&ok[0]);
	const bool watching         = fields[2].toInt(&ok[1]) != 0;
	const int volume            = fields[3].toInt(&ok[2]);

	if (!ok[0] || !ok[1] || !ok[2]) {
		return true;
	}

	// Only from someone who could be watching: in this client's channel or one linked to it, as the server
	// requires before it relays them any video. Reports travel as plugin data, which the server passes to
	// whoever it is addressed to wherever they are, and stream ids are counted up from one, so anyone on the
	// server could otherwise appear in the list of viewers and set off the viewer sounds.
	const ClientUser *self   = ClientUser::get(Global::get().uiSession);
	const ClientUser *viewer = ClientUser::get(viewerSession);
	const bool couldWatch    = self && viewer && self->cChannel && viewer->cChannel
							&& (viewer->cChannel == self->cChannel || self->cChannel->allLinks().contains(viewer->cChannel));

	// Only about a stream this client is sending right now: a report that arrives after the share it was
	// about has ended must not make it look watched once the next one starts.
	const bool own = couldWatch
					 && ((m_videoBroadcaster && m_videoBroadcaster->isActive()
						  && m_videoBroadcaster->streamID() == streamID)
						 || (m_screenVideoBroadcaster && m_screenVideoBroadcaster->isActive()
							 && m_screenVideoBroadcaster->streamID() == streamID));

	if (own && watching) {
		m_ownStreamViewers[streamID][viewerSession] = std::clamp(volume, -1, 1000);
	} else {
		const auto it = m_ownStreamViewers.find(streamID);
		if (it != m_ownStreamViewers.end()) {
			it->second.erase(viewerSession);
		}
	}

	refreshOwnViewers();

	return true;
}

void MainWindow::resetScreenShareViewerSounds() {
	m_screenShareSoundViewers.clear();
	m_screenShareLeavingViewers.clear();

	if (m_screenShareViewerSoundTimer) {
		m_screenShareViewerSoundTimer->stop();
	}
}

void MainWindow::updateScreenShareViewerSounds() {
	if (!m_screenVideoBroadcaster || !m_screenVideoBroadcaster->isActive()) {
		// The share itself ended: its viewers did not leave it, so no sound - and the next share starts with
		// nobody watching.
		resetScreenShareViewerSounds();

		return;
	}

	std::set< unsigned int > watchingNow;
	const auto stream = m_ownStreamViewers.find(m_screenVideoBroadcaster->streamID());
	if (stream != m_ownStreamViewers.end()) {
		for (const auto &viewer : stream->second) {
			watchingNow.insert(viewer.first);
		}
	}

	const qint64 now = QDateTime::currentMSecsSinceEpoch();
	bool joined      = false;
	bool left        = false;

	for (const unsigned int viewer : watchingNow) {
		if (m_screenShareSoundViewers.insert(viewer).second) {
			joined = true;
			qInfo("Video: session %u started watching the screen share", viewer);
		} else {
			// Back within the grace period (or never really gone): no sound either way.
			m_screenShareLeavingViewers.erase(viewer);
		}
	}

	// A resize gives the share a new stream id, and every viewer's client then unsubscribes from the old one
	// and subscribes to the new one. For the moment in between they are not watching the current id. That
	// is not anyone leaving, so for a short while after the id changes a viewer who vanishes is only
	// marked, and announced as gone if they have not come back by then. Outside that window a viewer who
	// stops watching is announced at once.
	const qint64 graceEnds = m_screenShareStreamChangedMsec + SCREEN_SHARE_RESUBSCRIBE_GRACE_MSEC;

	for (auto it = m_screenShareSoundViewers.begin(); it != m_screenShareSoundViewers.end();) {
		const unsigned int viewer = *it;

		if (watchingNow.count(viewer) > 0) {
			++it;
			continue;
		}

		const auto leaving = m_screenShareLeavingViewers.find(viewer);
		const qint64 due   = leaving != m_screenShareLeavingViewers.end() ? leaving->second : graceEnds;

		if (now < due) {
			m_screenShareLeavingViewers[viewer] = due;
			++it;
			continue;
		}

		m_screenShareLeavingViewers.erase(viewer);
		it   = m_screenShareSoundViewers.erase(it);
		left = true;
		qInfo("Video: session %u stopped watching the screen share", viewer);
	}

	if (!m_screenShareLeavingViewers.empty() && m_screenShareViewerSoundTimer) {
		qint64 next = m_screenShareLeavingViewers.begin()->second;
		for (const auto &leaving : m_screenShareLeavingViewers) {
			next = std::min(next, leaving.second);
		}
		m_screenShareViewerSoundTimer->start(static_cast< int >(std::max< qint64 >(0, next - now) + 1));
	}

	// One sound for whatever happened in this pass, even if several people arrived together - a pile of
	// identical chimes on top of each other says nothing more than one does. Silent while deafened, like
	// every other notification sound, and played at the notification volume set under Messages.
	const Settings &s = Global::get().s;

	const auto play = [&s](bool enabled, const char *sample) {
		AudioOutputPtr ao   = Global::get().ao;
		const char *outcome = !enabled ? "off in settings" : s.bDeaf ? "deafened" : !ao ? "no audio output" : nullptr;

		if (!outcome) {
			outcome = ao->playSample(QLatin1String(sample), s.notificationVolume) ? "played" : "failed to play";
		}

		qInfo("Video: screen-share viewer sound %s: %s", sample, outcome);
	};

	if (joined) {
		play(s.bScreenShareViewerJoinSound, ":/ScreenShareViewerJoined.ogg");
	}

	if (left) {
		play(s.bScreenShareViewerLeaveSound, ":/ScreenShareViewerLeft.ogg");
	}
}

void MainWindow::refreshOwnViewers() {
	if (!m_videoGrid) {
		return;
	}

	const auto viewersOf = [this](const VideoBroadcaster *broadcaster) {
		std::vector< VideoGrid::Viewer > viewers;

		if (!broadcaster || !broadcaster->isActive()) {
			return viewers;
		}

		const auto it = m_ownStreamViewers.find(broadcaster->streamID());
		if (it == m_ownStreamViewers.end()) {
			return viewers;
		}

		// Anyone who has left the server is not watching any more, whether or not their client said so.
		for (auto viewer = it->second.begin(); viewer != it->second.end();) {
			const ClientUser *user = ClientUser::get(viewer->first);
			if (!user) {
				viewer = it->second.erase(viewer);
				continue;
			}
			viewers.push_back({ user->qsName, viewer->second });
			++viewer;
		}

		std::sort(viewers.begin(), viewers.end(), [](const VideoGrid::Viewer &a, const VideoGrid::Viewer &b) {
			return a.name.compare(b.name, Qt::CaseInsensitive) < 0;
		});

		return viewers;
	};

	// Streams that have ended are forgotten: their ids will not be reported on again.
	for (auto it = m_ownStreamViewers.begin(); it != m_ownStreamViewers.end();) {
		const bool current = (m_videoBroadcaster && m_videoBroadcaster->isActive()
							  && m_videoBroadcaster->streamID() == it->first)
							 || (m_screenVideoBroadcaster && m_screenVideoBroadcaster->isActive()
								 && m_screenVideoBroadcaster->streamID() == it->first);
		it = current ? std::next(it) : m_ownStreamViewers.erase(it);
	}

	m_videoGrid->setOwnViewers(false, viewersOf(m_videoBroadcaster));
	m_videoGrid->setOwnViewers(true, viewersOf(m_screenVideoBroadcaster));

	updateScreenShareViewerSounds();
}

void MainWindow::setupGui() {
	updateWindowTitle();
	setCentralWidget(qtvUsers);
	setAcceptDrops(true);

	setupVideoGrid();

	m_sizeGrip = new QSizeGrip(this);
	m_sizeGrip->setFixedSize(18, 18);
	m_sizeGrip->setToolTip(tr("Drag to resize the window"));
	m_sizeGrip->raise();
	setupVideoBroadcast();
	setupScreenShare();
	setupScreenAwake();

#ifdef Q_OS_MAC
	QMenu *qmWindow = new QMenu(tr("&Window"), this);
	menubar->insertMenu(qmHelp->menuAction(), qmWindow);
#	if QT_VERSION >= QT_VERSION_CHECK(6, 4, 0)
	qmWindow->addAction(tr("Minimize"), QKeySequence(tr("Ctrl+M")), this, &MainWindow::showMinimized);
#	else
	qmWindow->addAction(tr("Minimize"), this, SLOT(showMinimized()), QKeySequence(tr("Ctrl+M")));
#	endif

	qtvUsers->setAttribute(Qt::WA_MacShowFocusRect, false);
	qteChat->setAttribute(Qt::WA_MacShowFocusRect, false);
	qteChat->setFrameShape(QFrame::NoFrame);
	qteLog->setFrameStyle(QFrame::NoFrame);
#endif

	LogDocument *ld = new LogDocument(qteLog);
	qteLog->setDocument(ld);

	qteLog->document()->setMaximumBlockCount(Global::get().s.iMaxLogBlocks);
	qteLog->document()->setDefaultStyleSheet(qApp->styleSheet());

	pmModel = new UserModel(qtvUsers);
	qtvUsers->setModel(pmModel);
	qtvUsers->setRowHidden(0, QModelIndex(), true);
	qtvUsers->ensurePolished();

	QObject::connect(this, &MainWindow::userAddedChannelListener, pmModel, &UserModel::addChannelListener);
	QObject::connect(
		this, &MainWindow::userRemovedChannelListener, pmModel,
		static_cast< void (UserModel::*)(const ClientUser *, const Channel *) >(&UserModel::removeChannelListener));
	QObject::connect(Global::get().channelListenerManager.get(), &ChannelListenerManager::localVolumeAdjustmentsChanged,
					 pmModel, &UserModel::on_channelListenerLocalVolumeAdjustmentChanged);
	QObject::connect(pmModel, &UserModel::userMoved, this, &MainWindow::on_user_moved);

	// connect slots to PluginManager
	QObject::connect(pmModel, &UserModel::userAdded, Global::get().pluginManager, &PluginManager::on_userAdded);
	QObject::connect(pmModel, &UserModel::userRemoved, Global::get().pluginManager, &PluginManager::on_userRemoved);
	QObject::connect(pmModel, &UserModel::channelAdded, Global::get().pluginManager, &PluginManager::on_channelAdded);
	QObject::connect(pmModel, &UserModel::channelRemoved, Global::get().pluginManager,
					 &PluginManager::on_channelRemoved);
	QObject::connect(pmModel, &UserModel::channelRenamed, Global::get().pluginManager,
					 &PluginManager::on_channelRenamed);

	qaAudioMute->setChecked(Global::get().s.bMute);
	qaAudioDeaf->setChecked(Global::get().s.bDeaf);

	updateAudioToolTips();

#ifdef USE_NO_TTS
	qaAudioTTS->setChecked(false);
	qaAudioTTS->setDisabled(true);
#else
	qaAudioTTS->setChecked(Global::get().s.bTTS);
#endif
	qaFilterToggle->setChecked(Global::get().s.bFilterActive);
	on_qaFilterToggle_triggered();

	qaHelpWhatsThis->setShortcuts(QKeySequence::WhatsThis);
#ifdef NO_UPDATE_CHECK
	// The check asks upstream's update.mumble.info, which knows nothing of this fork's releases. Asked
	// about a development build it answers with an upstream snapshot to download instead.
	qaHelpVersionCheck->setVisible(false);
#endif

	qaConfigMinimal->setChecked(Global::get().s.bMinimalView);
	qaConfigHideFrame->setChecked(Global::get().s.bHideFrame);

	connect(gsResetAudio, SIGNAL(down(QVariant)), qaAudioReset, SLOT(trigger()));
	connect(gsUnlink, SIGNAL(down(QVariant)), qaAudioUnlink, SLOT(trigger()));
	connect(gsMinimal, SIGNAL(down(QVariant)), qaConfigMinimal, SLOT(trigger()));

	dtbLogDockTitle = new DockTitleBar();
	qdwLog->setTitleBarWidget(dtbLogDockTitle);

	for (QWidget *w : qdwLog->findChildren< QWidget * >()) {
		w->installEventFilter(dtbLogDockTitle);
		w->setMouseTracking(true);
	}

	dtbChatDockTitle = new DockTitleBar();
	qdwChat->setTitleBarWidget(dtbChatDockTitle);
	qdwChat->installEventFilter(dtbChatDockTitle);
	qteChat->setDefaultText(tr("<center>Not connected</center>"), true);
	qteChat->setEnabled(false);

	QWidget *dummyTitlebar = new QWidget(qdwMinimalViewNote);
	qdwMinimalViewNote->setTitleBarWidget(dummyTitlebar);

	setShowDockTitleBars((Global::get().s.wlWindowLayout == Settings::LayoutCustom) && !Global::get().s.bLockLayout);

#ifdef Q_OS_MAC
	// Workaround for QTBUG-3116 -- using a unified toolbar on Mac OS X
	// and using restoreGeometry before the window has updated its frameStrut
	// causes the MainWindow to jump around on screen on launch.  Workaround
	// is to call show() to update the frameStrut and set the windowOpacity to
	// 0 to hide any graphical glitches that occur when we add stuff to the
	// window.
	setWindowOpacity(0.0f);
	show();
#endif

	connect(qtvUsers->selectionModel(), SIGNAL(currentChanged(const QModelIndex &, const QModelIndex &)),
			SLOT(qtvUserCurrentChanged(const QModelIndex &, const QModelIndex &)));

	// QtCreator and uic.exe do not allow adding arbitrary widgets
	// such as a MUComboBox to a QToolbar, even though they are supported.
	qcbTransmitMode = new MUComboBox(qtIconToolbar);
	qcbTransmitMode->setObjectName(QLatin1String("qcbTransmitMode"));
	qcbTransmitMode->addItem(tr("Continuous"));
	qcbTransmitMode->addItem(tr("Voice Activity"));
	qcbTransmitMode->addItem(tr("Push-to-Talk"));

	qaTransmitModeSeparator = qtIconToolbar->insertSeparator(qaConfigDialog);
	qaTransmitMode          = qtIconToolbar->insertWidget(qaTransmitModeSeparator, qcbTransmitMode);

	connect(qcbTransmitMode, SIGNAL(activated(int)), this, SLOT(qcbTransmitMode_activated(int)));

	updateTransmitModeComboBox(Global::get().s.atTransmit);

#ifdef Q_OS_WIN
	setupView(false);
#endif

	const bool restoredLayout = loadState(Global::get().s.bMinimalView, true);

	// A restored layout already has the log and chat docks and the toolbar where it saved them, so they are
	// not put back in place here. Doing so is not just redundant but unsafe: when the saved window is
	// maximized (or full screen), Qt keeps a copy of the restored layout to apply once the window reaches its
	// final size, and that copy points at the layout items of every dock and toolbar. removeDockWidget() and
	// addToolBar() delete those items without updating the copy, and the next splitDockWidget() or the first
	// resize puts the copy - deleted items and all - back into the live layout. On Windows that crashed every
	// start, a maximized window with the video dock across the top being enough.
	setupView(false, !restoredLayout);

#ifdef Q_OS_MAC
	setWindowOpacity(1.0f);
#endif
}

void MainWindow::updateWindowTitle() {
	QString title;
	if (Global::get().s.bMinimalView) {
		title = tr("Mumble - Minimal View");
	} else {
		title = tr("Mumble");
	}

	// Show the server this client is connected to, e.g. "Mumble - My Server". m_connectedServerName is empty
	// while disconnected, which leaves the title as plain "Mumble".
	if (!m_connectedServerName.isEmpty()) {
		title = tr("%1 - %2").arg(title, m_connectedServerName);
	}

	if (!Global::get().windowTitlePostfix.isEmpty()) {
		title += QString::fromLatin1(" | %1").arg(Global::get().windowTitlePostfix);
	}

	setWindowTitle(title);
}

void MainWindow::updateToolbar(const bool reposition) {
	bool layoutIsCustom = Global::get().s.wlWindowLayout == Settings::LayoutCustom;
	qtIconToolbar->setMovable(layoutIsCustom && !Global::get().s.bLockLayout);

	if (!reposition) {
		return;
	}

	// Update the toolbar so the movable flag takes effect.
	if (layoutIsCustom) {
		// Update the toolbar, but keep it in place.
		addToolBar(toolBarArea(qtIconToolbar), qtIconToolbar);
	} else {
		// Update the toolbar, and ensure it is at the top of the window.
		addToolBar(Qt::TopToolBarArea, qtIconToolbar);
	}
}

void MainWindow::updateFavoriteButton() {
	if (Global::get().uiSession == 0) {
		qaServerAddToFavorites->setEnabled(false);
	} else {
		QString host, uname, pw;
		unsigned short port;
		Global::get().sh->getConnectionInfo(host, port, uname, pw);
		qaServerAddToFavorites->setEnabled(!Global::get().db->isFavorite(host, port));
	}
}

// Sets whether or not to show the title bars on the MainWindow's
// dock widgets.
void MainWindow::setShowDockTitleBars(bool doShow) {
	dtbLogDockTitle->setEnabled(doShow);
	dtbChatDockTitle->setEnabled(doShow);
}

MainWindow::~MainWindow() {
	delete qwPTTButtonWidget;
	delete qdwLog->titleBarWidget();
	delete pmModel;
	delete qtvUsers;
	delete Channel::get(Mumble::ROOT_CHANNEL_ID);
}

void MainWindow::msgBox(QString msg) {
	MessageBoxEvent *mbe = new MessageBoxEvent(msg);
	QApplication::postEvent(this, mbe);
}

#ifdef Q_OS_WIN
bool MainWindow::nativeEvent(const QByteArray &, void *message, qintptr *) {
	MSG *msg = reinterpret_cast< MSG * >(message);
	if (msg->message == WM_DEVICECHANGE && msg->wParam == DBT_DEVNODES_CHANGED)
		uiNewHardware++;

	return false;
}
#endif

void MainWindow::resizeEvent(QResizeEvent *e) {
	QMainWindow::resizeEvent(e);

	if (m_sizeGrip) {
		m_sizeGrip->move(width() - m_sizeGrip->width(), height() - m_sizeGrip->height());
		m_sizeGrip->raise();
	}
}

void MainWindow::closeEvent(QCloseEvent *e) {
	ServerHandlerPtr sh               = Global::get().sh;
	QuitBehavior quitBehavior         = Global::get().s.quitBehavior;
	const bool alwaysAsk              = quitBehavior == QuitBehavior::ALWAYS_ASK;
	const bool askDueToConnected      = sh && sh->isRunning() && quitBehavior == QuitBehavior::ASK_WHEN_CONNECTED;
	const bool alwaysMinimize         = quitBehavior == QuitBehavior::ALWAYS_MINIMIZE;
	const bool minimizeDueToConnected = sh && sh->isRunning() && quitBehavior == QuitBehavior::MINIMIZE_WHEN_CONNECTED;

	if (!forceQuit && (alwaysAsk || askDueToConnected)) {
		QMessageBox mb(QMessageBox::Warning, QLatin1String("Mumble"),
					   tr("Are you sure you want to close Mumble? Perhaps you prefer to minimize it instead?"),
					   QMessageBox::NoButton, this);
		QCheckBox *qcbRemember   = new QCheckBox(tr("Remember this setting"));
		QPushButton *qpbClose    = mb.addButton(tr("Close"), QMessageBox::YesRole);
		QPushButton *qpbMinimize = mb.addButton(tr("Minimize"), QMessageBox::NoRole);
		QPushButton *qpbCancel   = mb.addButton(tr("Cancel"), QMessageBox::RejectRole);
		mb.setDefaultButton(qpbClose);
		mb.setEscapeButton(qpbCancel);
		mb.setCheckBox(qcbRemember);
		mb.exec();
		if (mb.clickedButton() == qpbMinimize) {
			setWindowState(windowState() | Qt::WindowMinimized);
			e->ignore();

			// If checkbox is checked and not connected, always minimize
			// If checkbox is checked and connected, always minimize when connected
			if (qcbRemember->isChecked() && !(sh && sh->isRunning())) {
				Global::get().s.quitBehavior = QuitBehavior::ALWAYS_MINIMIZE;
			} else if (qcbRemember->isChecked()) {
				Global::get().s.quitBehavior = QuitBehavior::MINIMIZE_WHEN_CONNECTED;
			}

			return;
		} else if (mb.clickedButton() == qpbCancel) {
			e->ignore();
			return;
		}

		// If checkbox is checked, quit always
		if (qcbRemember->isChecked()) {
			Global::get().s.quitBehavior = QuitBehavior::ALWAYS_QUIT;
		}
	} else if (!forceQuit && (alwaysMinimize || minimizeDueToConnected)) {
		setWindowState(windowState() | Qt::WindowMinimized);
		e->ignore();
		return;
	}

	sh.reset();

	// Closing normally means the window state restored at startup did not crash us, even when the window was
	// closed before releaseWindowStateLatch()'s timer got to say so.
	releaseWindowStateLatch();
	storeState(Global::get().s.bMinimalView);

	if (Global::get().talkingUI && Global::get().talkingUI->isVisible()) {
		// Save the TalkingUI's position if it is visible
		// Note that we explicitly don't save the whole geometry as the TalkingUI's size
		// is a flexible thing that'll adjust automatically anyways.
		Global::get().s.qpTalkingUI_Position = Global::get().talkingUI->pos();
	}

	if (m_searchDialog) {
		// Save position of search dialog
		Global::get().s.searchDialogPosition = { m_searchDialog->x(), m_searchDialog->y() };
	}

	if (qwPTTButtonWidget) {
		qwPTTButtonWidget->close();
		qwPTTButtonWidget->deleteLater();
		qwPTTButtonWidget = nullptr;
	}
	Global::get().bQuit = true;

	QMainWindow::closeEvent(e);

	qApp->exit(restartOnQuit ? MUMBLE_EXIT_CODE_RESTART : 0);
}

void MainWindow::hideEvent(QHideEvent *e) {
#ifdef USE_OVERLAY
	if (Global::get().ocIntercept) {
		QMetaObject::invokeMethod(Global::get().ocIntercept, "hideGui", Qt::QueuedConnection);
		e->ignore();
		return;
	}
#endif
	QMainWindow::hideEvent(e);
}

void MainWindow::showEvent(QShowEvent *e) {
	QMainWindow::showEvent(e);

	if (m_windowStateLatchHeld) {
		// Qt applies a restored layout to a window that starts maximized or full screen only as the window
		// gets its final size, and keeps retrying for 150 ms after each resize. Two seconds is well past that
		// and past the window manager's own resizing. A second show before then just schedules a second,
		// harmless call.
		QTimer::singleShot(2000, this, &MainWindow::releaseWindowStateLatch);
	}
}

void MainWindow::changeEvent(QEvent *e) {
	// Parse minimize event
	if (e->type() == QEvent::WindowStateChange) {
		// This code block is not triggered on (X)Wayland due to a Qt bug we can do nothing about (QTBUG-74310)
		QWindowStateChangeEvent *windowStateEvent = static_cast< QWindowStateChangeEvent * >(e);
		if (windowStateEvent) {
			bool wasMinimizedState = (windowStateEvent->oldState() & Qt::WindowMinimized);
			bool isMinimizedState  = (windowState() & Qt::WindowMinimized);

			if (!wasMinimizedState && isMinimizedState) {
				// Captured right now, while the layout is still whatever the user actually left it as -
				// see m_preMinimizeDockState - before Qt's own minimize/restore round trip gets a chance
				// to touch it.
				m_preMinimizeDockState = saveState(stateVersion());

				emit windowMinimized();
			} else if (wasMinimizedState && !isMinimizedState && !m_preMinimizeDockState.isEmpty()) {
				// Restored - put the dock/toolbar layout back exactly as it was a moment ago, overwriting
				// whatever Qt's own restore-from-minimized did to splitter proportions. Deliberately just
				// restoreState(), not the full loadState()/storeState() pair used for cross-session
				// persistence: those also touch window geometry and Settings-backed disk state, neither
				// of which this in-session round trip has any business writing to.
				restoreState(m_preMinimizeDockState, stateVersion());
			}

			return;
		}
	}

	// The window has just received focus after being in the background
	if (e->type() == QEvent::ActivationChange) {
		if (isActiveWindow()) {
			emit windowActivated();
		}
		return;
	}

	if (e->type() == QEvent::ThemeChange) {
		Themes::apply();
	}

	QWidget::changeEvent(e);
}

void MainWindow::keyPressEvent(QKeyEvent *e) {
	// Pressing F6 switches between the main
	// window's main widgets, making it easier
	// to navigate Mumble's MainWindow with only
	// a keyboard.
	if (e->key() == Qt::Key_F6) {
		focusNextMainWidget();
	} else {
		QMainWindow::keyPressEvent(e);
	}
}

/// focusNextMainWidget switches the focus to the next main
/// widget of the MainWindow.
///
/// This is used to implement behavior where pressing F6
/// switches between major elements of an application.
/// This behavior is for example seen in Windows's (File) Explorer.
///
/// The main widgets are qteLog (the log view), qteChat (chat input bar)
/// and qtvUsers (users tree view).
void MainWindow::focusNextMainWidget() {
	QWidget *mainFocusWidgets[] = {
		qteLog,
		qteChat,
		qtvUsers,
	};
	const int numMainFocusWidgets = sizeof(mainFocusWidgets) / sizeof(mainFocusWidgets[0]);

	int currentMainFocusWidgetIndex = -1;

	QWidget *w = focusWidget();
	for (int i = 0; i < numMainFocusWidgets; i++) {
		QWidget *mainFocusWidget = mainFocusWidgets[i];
		if (w == mainFocusWidget || w->isAncestorOf(mainFocusWidget)) {
			currentMainFocusWidgetIndex = i;
			break;
		}
	}

	Q_ASSERT(currentMainFocusWidgetIndex != -1);

	int nextMainFocusWidgetIndex = (currentMainFocusWidgetIndex + 1) % numMainFocusWidgets;
	QWidget *nextMainFocusWidget = mainFocusWidgets[nextMainFocusWidgetIndex];
	nextMainFocusWidget->setFocus();
}

void MainWindow::updateAudioToolTips() {
	if (Global::get().s.bMute)
		qaAudioMute->setToolTip(tr("Unmute yourself"));
	else
		qaAudioMute->setToolTip(tr("Mute yourself"));

	if (Global::get().s.bDeaf)
		qaAudioDeaf->setToolTip(tr("Undeafen yourself"));
	else
		qaAudioDeaf->setToolTip(tr("Deafen yourself"));
}

void MainWindow::updateUserModel() {
	UserModel *um = static_cast< UserModel * >(qtvUsers->model());
	um->forceVisualUpdate();
}

void MainWindow::updateTransmitModeComboBox(Settings::AudioTransmit newMode) {
	switch (newMode) {
		case Settings::Continuous:
			qcbTransmitMode->setCurrentIndex(0);
			return;
		case Settings::VAD:
			qcbTransmitMode->setCurrentIndex(1);
			return;
		case Settings::PushToTalk:
			qcbTransmitMode->setCurrentIndex(2);
			return;
	}
}

QMenu *MainWindow::createPopupMenu() {
	if ((Global::get().s.wlWindowLayout == Settings::LayoutCustom) && !Global::get().s.bLockLayout) {
		// We have to explicitly create a menu here instead of simply referring to QMainWindow::createPopupMenu as we
		// don't want a toggle for showing/hiding the minimal view note (which is also present as a QDockWidget). Thus,
		// we have to explicitly add only those widgets that we really want to be toggleable.
		QMenu *menu = new QMenu(this);
		menu->addAction(qdwChat->toggleViewAction());
		menu->addAction(qdwLog->toggleViewAction());
		menu->addAction(qtIconToolbar->toggleViewAction());

		if (m_videoDock) {
			menu->addAction(m_videoDock->toggleViewAction());
		}

		return menu;
	}

	return nullptr;
}

Channel *MainWindow::getContextMenuChannel() {
	if (cContextChannel)
		return cContextChannel.data();

	return nullptr;
}

ClientUser *MainWindow::getContextMenuUser() {
	if (cuContextUser)
		return cuContextUser.data();

	return nullptr;
}

ContextMenuTarget MainWindow::getContextMenuTargets() {
	ContextMenuTarget target;

	if (Global::get().uiSession != 0) {
		QModelIndex idx;

		if (!qpContextPosition.isNull())
			idx = qtvUsers->indexAt(qpContextPosition);

		if (!idx.isValid())
			idx = qtvUsers->currentIndex();

		target.user    = pmModel->getUser(idx);
		target.channel = pmModel->getChannel(idx);

		if (!target.user)
			target.user = getContextMenuUser();

		if (!target.channel)
			target.channel = getContextMenuChannel();
	}

	cuContextUser     = target.user;
	cContextChannel   = target.channel;
	qpContextPosition = QPoint();

	return target;
}

bool MainWindow::handleSpecialContextMenu(const QUrl &url, const QPoint &pos_, bool focus) {
	// This method abuses QUrls for internal data serialization
	// The protocol, host and path parts of the URL may contain
	// special values which are only parsable by this method.

	if (url.scheme() == QString::fromLatin1("clientid")) {
		bool ok = false;
		QString maybeUserHash(url.host());
		if (maybeUserHash.length() == 40) {
			ClientUser *cu = pmModel->getUser(maybeUserHash);
			if (cu) {
				cuContextUser = cu;
				ok            = true;
			}
		} else {
			// We expect the host part of the URL to contain the user id in the format
			// id.<id>
			// where <id> is the user id as integer. This is necessary, because QUrl parses
			// plain integers in the host field as IP addresses
			QByteArray qbaServerDigest = QByteArray::fromBase64(url.path().remove(0, 1).toLatin1());
			QString id                 = url.host().split(".").value(1, "-1");
			cuContextUser              = ClientUser::get(id.toUInt(&ok, 10));
			ServerHandlerPtr sh        = Global::get().sh;
			ok                         = ok && sh && (qbaServerDigest == sh->qbaDigest);
		}
		if (ok && cuContextUser) {
			if (focus) {
				qtvUsers->setCurrentIndex(pmModel->index(cuContextUser.data()));
				qteChat->setFocus();
			} else {
				qpContextPosition = QPoint();
				qmUser->exec(pos_, nullptr);
			}
		}
		cuContextUser.clear();
	} else if (url.scheme() == QString::fromLatin1("channelid")) {
		// We expect the host part of the URL to contain the channel id in the format
		// id.<id>
		// where <id> is the channel id as integer. This is necessary, because QUrl parses
		// plain integers in the host field as IP addresses
		bool ok;
		QByteArray qbaServerDigest = QByteArray::fromBase64(url.path().remove(0, 1).toLatin1());
		QString id                 = url.host().split(".").value(1, "-1");
		cContextChannel            = Channel::get(id.toUInt(&ok, 10));
		ServerHandlerPtr sh        = Global::get().sh;
		ok                         = ok && sh && (qbaServerDigest == sh->qbaDigest);
		if (ok) {
			if (focus) {
				qtvUsers->setCurrentIndex(pmModel->index(cContextChannel.data()));
				qteChat->setFocus();
			} else {
				qpContextPosition = QPoint();
				qmChannel->exec(pos_, nullptr);
			}
		}
		cContextChannel.clear();
	} else {
		return false;
	}
	return true;
}

void MainWindow::on_qtvUsers_customContextMenuRequested(const QPoint &mpos, bool usePositionForGettingContext) {
	QModelIndex idx = qtvUsers->indexAt(mpos);
	if (!idx.isValid() || !usePositionForGettingContext) {
		idx = qtvUsers->currentIndex();
	} else {
		qtvUsers->setCurrentIndex(idx);
	}

	ClientUser *p    = pmModel->getUser(idx);
	Channel *channel = pmModel->getChannel(idx);

	qpContextPosition = mpos;
	if (pmModel->isChannelListener(idx)) {
		// Have a separate context menu for listeners
		QModelIndex parent = idx.parent();

		if (parent.isValid()) {
			// Find the channel in which the action was triggered and set it
			// in order to be able to obtain it in the action itself
			cContextChannel = pmModel->getChannel(parent);
		}
		cuContextUser.clear();
		qmListener->exec(qtvUsers->mapToGlobal(mpos), nullptr);
		cuContextUser.clear();
		cContextChannel.clear();
	} else {
		if (p) {
			cuContextUser.clear();
			if (!usePositionForGettingContext) {
				cuContextUser = p;
			}

			qmUser->exec(qtvUsers->mapToGlobal(mpos), nullptr);
			cuContextUser.clear();
		} else {
			cContextChannel.clear();

			if (!usePositionForGettingContext && channel) {
				cContextChannel = channel;
			}

			qmChannel->exec(qtvUsers->mapToGlobal(mpos), nullptr);
			cContextChannel.clear();
		}
	}
	qpContextPosition = QPoint();
}

void MainWindow::on_qteLog_customContextMenuRequested(const QPoint &mpos) {
	QString link = qteLog->anchorAt(mpos);
	if (!link.isEmpty()) {
		QUrl l(link);

		if (handleSpecialContextMenu(l, qteLog->mapToGlobal(mpos)))
			return;
	}

	QPoint contentPosition =
		QPoint(QApplication::isRightToLeft()
				   ? (qteLog->horizontalScrollBar()->maximum() - qteLog->horizontalScrollBar()->value())
				   : qteLog->horizontalScrollBar()->value(),
			   qteLog->verticalScrollBar()->value());
	QMenu *menu = qteLog->createStandardContextMenu(mpos + contentPosition);

	QTextCursor cursor  = qteLog->cursorForPosition(mpos);
	QTextCharFormat fmt = cursor.charFormat();

	// Work around imprecise cursor image identification
	// Apparently, the cursor is shifted half the characters width to the right on the image
	// element. This is in contrast to hyperlinks for example, which have correct edge detection.
	// For the image, we get the right half (plus the left half of the next character) for the
	// image, and have to move the cursor forward to also detect on the left half of the image
	// (plus the right half of the previous character).
	// It is unclear why we have to use NextCharacter instead of PreviousCharacter.
	if (fmt.objectType() == QTextFormat::NoObject) {
		cursor.movePosition(QTextCursor::NextCharacter);
		fmt = cursor.charFormat();
	}
	if (cursor.charFormat().isImageFormat()) {
		menu->addSeparator();
		menu->addAction(tr("Save Image As..."), this, SLOT(saveImageAs(void)));

		QAction *testItem = menu->addAction(tr("Open Image"));
		connect(testItem, &QAction::triggered, this, &MainWindow::showImageDialog);

		qtcSaveImageCursor = cursor;
	}

	menu->addSeparator();
	menu->addAction(tr("Clear"), qteLog, SLOT(clear(void)));
	menu->exec(qteLog->mapToGlobal(mpos));
	delete menu;
}

void MainWindow::saveImageAs() {
	QDateTime now = QDateTime::currentDateTime();
	QString defaultFname =
		QString::fromLatin1("Mumble-%1.jpg").arg(now.toString(QString::fromLatin1("yyyy-MM-dd-HHmmss")));

	QString fname = QFileDialog::getSaveFileName(this, tr("Save Image File"), getImagePath(defaultFname),
												 tr("Images (*.png *.jpg *.jpeg)"));
	if (fname.isNull()) {
		return;
	}

	QString resName = qtcSaveImageCursor.charFormat().toImageFormat().name();
	QVariant res    = qteLog->document()->resource(QTextDocument::ImageResource, resName);
	QImage img      = res.value< QImage >();
	bool ok         = img.save(fname);
	if (!ok) {
		// In case fname did not contain a file extension, try saving with an
		// explicit format.
		ok = img.save(fname, "PNG");
	}

	updateImagePath(fname);

	if (!ok) {
		Global::get().l->log(Log::Warning, tr("Could not save image: %1").arg(fname.toHtmlEscaped()));
	}
}

QString MainWindow::getImagePath(QString filename) const {
	if (Global::get().s.qsImagePath.isEmpty() || !QDir(Global::get().s.qsImagePath).exists()) {
		Global::get().s.qsImagePath = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
	}
	if (filename.isEmpty()) {
		return Global::get().s.qsImagePath;
	}
	return Global::get().s.qsImagePath + QDir::separator() + filename;
}

void MainWindow::updateImagePath(QString filepath) const {
	QFileInfo fi(filepath);
	Global::get().s.qsImagePath = fi.absolutePath();
}

void MainWindow::setTransmissionMode(Settings::AudioTransmit mode) {
	if (Global::get().s.atTransmit != mode) {
		Global::get().s.atTransmit = mode;

		switch (mode) {
			case Settings::Continuous:
				Global::get().l->log(Log::Information, tr("Transmit Mode set to Continuous"));
				break;
			case Settings::VAD:
				Global::get().l->log(Log::Information, tr("Transmit Mode set to Voice Activity"));
				break;
			case Settings::PushToTalk:
				Global::get().l->log(Log::Information, tr("Transmit Mode set to Push-to-Talk"));
				break;
		}

		emit transmissionModeChanged(mode);
	}
}

void MainWindow::on_qaSearch_triggered() {
	toggleSearchDialogVisibility();
}

void MainWindow::toggleSearchDialogVisibility() {
	if (!m_searchDialog) {
		m_searchDialog = new Search::SearchDialog(this);

		QPoint position = Global::get().s.searchDialogPosition;

		if (position == Settings::UNSPECIFIED_POSITION) {
			// Get MainWindow's position on screen
			position = mapToGlobal(QPoint(0, 0));
		}

		if (Mumble::QtUtils::positionIsOnScreen(position)) {
			// Move the search dialog to the same origin as the MainWindow is
			m_searchDialog->move(position);
		}
	}

	m_searchDialog->setVisible(!m_searchDialog->isVisible());
}

void MainWindow::enableRecording(bool recordingAllowed) {
	qaRecording->setEnabled(recordingAllowed);

	Global::get().recordingAllowed = recordingAllowed;

	if (!recordingAllowed && voiceRecorderDialog) {
		voiceRecorderDialog->reject();
	}
}

void MainWindow::on_user_moved(unsigned int sessionID, const std::optional< unsigned int > &prevChannelID,
							   unsigned int newChannelID) {
	if (sessionID == Global::get().uiSession && prevChannelID.has_value()) {
		if (prevChannelID != m_movedBackFromChannel) {
			// Add to stack of previous channels
			m_previousChannels.push(prevChannelID.value());
			qaMoveBack->setEnabled(true);
		} else {
			m_movedBackFromChannel.reset();
		}
	}

	(void) newChannelID;
}

void MainWindow::on_qaMoveBack_triggered() {
	if (m_previousChannels.empty()) {
		return;
	}

	Channel *prevChannel = Channel::get(m_previousChannels.top());
	m_previousChannels.pop();

	if (!prevChannel) {
		Global::get().l->log(Log::Warning,
							 tr("The channel you have been in previously no longer exists on this server."));
		qaMoveBack->setEnabled(false);
		return;
	}

	ClientUser *self = ClientUser::get(Global::get().uiSession);
	if (!self) {
		qaMoveBack->setEnabled(false);
		return;
	}

	ServerHandlerPtr handler = Global::get().sh;
	if (!handler) {
		qaMoveBack->setEnabled(false);
		return;
	}

	// Setting this prevents the user's current channel to be added to the stack
	// of last visited channels. If it was added, the user could only ever cycle
	// between the last channel and the current one.
	m_movedBackFromChannel = self->cChannel->iId;
	handler->joinChannel(Global::get().uiSession, prevChannel->iId);

	qaMoveBack->setEnabled(!m_previousChannels.empty());
}

static void recreateServerHandler() {
	ServerHandlerPtr sh = Global::get().sh;
	if (sh && sh->isRunning()) {
		Global::get().mw->on_qaServerDisconnect_triggered();
		sh->disconnect();
		sh->wait();
		QCoreApplication::instance()->processEvents();
	}

	Global::get().sh.reset();
	while (sh && sh.use_count() > 1) {
		QThread::yieldCurrentThread();
	}
	sh.reset();

	sh = ServerHandlerPtr(new ServerHandler());
	sh->moveToThread(sh.get());
	Global::get().sh = sh;
	Global::get().mw->connect(sh.get(), SIGNAL(connected()), Global::get().mw, SLOT(serverConnected()));
	Global::get().mw->connect(sh.get(), SIGNAL(disconnected(QAbstractSocket::SocketError, QString)), Global::get().mw,
							  SLOT(serverDisconnected(QAbstractSocket::SocketError, QString)));
	Global::get().mw->connect(sh.get(), SIGNAL(error(QAbstractSocket::SocketError, QString)), Global::get().mw,
							  SLOT(resolverError(QAbstractSocket::SocketError, QString)));

	QObject::connect(sh.get(), &ServerHandler::disconnected, Global::get().talkingUI,
					 &TalkingUI::on_serverDisconnected);

	// We have to use direct connections for these here as the PluginManager must be able to access the connection's ID
	// and in order for that to be possible the (dis)connection process must not proceed in the background.
	Global::get().pluginManager->connect(sh.get(), &ServerHandler::connected, Global::get().pluginManager,
										 &PluginManager::on_serverConnected, Qt::DirectConnection);
	// We connect the plugin manager to "aboutToDisconnect" instead of "disconnect" in order for the slot to be
	// guaranteed to be completed *before* the actual disconnect logic (e.g. MainWindow::serverDisconnected) kicks in.
	// In order for that to work it is ESSENTIAL to use a DIRECT CONNECTION!
	Global::get().pluginManager->connect(sh.get(), &ServerHandler::aboutToDisconnect, Global::get().pluginManager,
										 &PluginManager::on_serverDisconnected, Qt::DirectConnection);
}

void MainWindow::openUrl(const QUrl &url) {
	if (Global::get().bQuit) {
		// A link that arrives while quitting (SocketRPC and D-Bus post them as events, and main() keeps
		// processing events while it waits for the connection to close) must not start a connection:
		// recreateServerHandler() waits for every other reference to the old handler to go, and main()
		// holds one for the whole of shutdown, so the client spun in that wait instead of exiting.
		return;
	}

	Global::get().l->log(Log::Information,
						 tr("Opening URL %1").arg(url.toString(QUrl::RemovePassword).toHtmlEscaped()));
	if (url.scheme() == QLatin1String("file")) {
		QFile f(url.toLocalFile());
		if (!f.exists() || !f.open(QIODevice::ReadOnly)) {
			Global::get().l->log(Log::Warning, tr("File does not exist"));
			return;
		}
		f.close();

		try {
			Settings newSettings;
			newSettings.load(f.fileName());

			std::swap(newSettings, Global::get().s);

			Global::get().l->log(Log::Warning, tr("Settings merged from file."));
		} catch (const std::exception &) {
			Global::get().l->log(Log::Warning, tr("Invalid settings file encountered."));
		}

		return;
	}

	if (url.scheme() != QLatin1String("mumble")) {
		Global::get().l->log(Log::Warning, tr("URL scheme is not 'mumble'"));
		return;
	}

	Version::full_t thisVersion   = Version::get();
	Version::full_t targetVersion = Version::UNKNOWN;

	QUrlQuery query(url);
	QString version = query.queryItemValue(QLatin1String("version"));
	if (version.size() > 0) {
		targetVersion = Version::fromString(version);
		if (targetVersion == Version::UNKNOWN) {
			// The version format is invalid
			Global::get().l->log(Log::Warning,
								 QObject::tr("The provided URL uses an invalid version format: \"%1\"").arg(version));
			return;
		}
	}

	// With no version parameter given assume the link refers to our version
	if (targetVersion == Version::UNKNOWN) {
		targetVersion = thisVersion;
	}

	// We can't handle URLs for versions < 1.2.0
	const bool isPre_120 = targetVersion < Version::fromComponents(1, 2, 0);
	// We also can't handle URLs for versions newer than the running Mumble instance
	const bool isFuture = thisVersion < targetVersion;

	if (isPre_120 || isFuture) {
		Global::get().l->log(
			Log::Warning,
			tr("This version of Mumble can't handle URLs for Mumble version %1").arg(Version::toString(targetVersion)));
		return;
	}

	QString host        = url.host();
	unsigned short port = static_cast< unsigned short >(url.port(DEFAULT_MUMBLE_PORT));
	QString user        = url.userName();
	QString pw          = url.password();
	qsDesiredChannel    = url.path();
	QString name;

	if (query.hasQueryItem(QLatin1String("title")))
		name = query.queryItemValue(QLatin1String("title"));

	if (Global::get().sh && Global::get().sh->isRunning()) {
		QString oHost, oUser, oPw;
		unsigned short oport;
		Global::get().sh->getConnectionInfo(oHost, oport, oUser, oPw);
		ClientUser *p = ClientUser::get(Global::get().uiSession);

		if ((user.isEmpty() || (p && p->iId >= 0) || (user == oUser))
			&& (host.isEmpty() || ((host == oHost) && (port == oport)))) {
			findDesiredChannel();
			return;
		}
	}

	Global::get().db->fuzzyMatch(name, user, pw, host, port);

	if (user.isEmpty()) {
		bool ok;
		user = QInputDialog::getText(this, tr("Connecting to %1").arg(url.toString()), tr("Enter username"),
									 QLineEdit::Normal, Global::get().s.qsUsername, &ok);
		if (!ok || user.isEmpty())
			return;
		Global::get().s.qsUsername = user;
	}

	if (name.isEmpty())
		name = QString::fromLatin1("%1@%2").arg(user).arg(host);

	keepSurvivingSharesOnlyFor(host, port, user);
	recreateServerHandler();

	Global::get().s.qsLastServer = name;
	rtLast                       = MumbleProto::Reject_RejectType_None;
	bRetryServer                 = true;
	qaServerDisconnect->setEnabled(true);
	Global::get().l->log(Log::Information,
						 tr("Connecting to server %1.").arg(Log::msgColor(host.toHtmlEscaped(), Log::Server)));
	Global::get().sh->setConnectionInfo(host, port, user, pw);
	Global::get().sh->start(QThread::TimeCriticalPriority);
}

/**
 * This function tries to join a desired channel on connect. It gets called
 * directly after server synchronization is completed.
 * @see void MainWindow::msgServerSync(const MumbleProto::ServerSync &msg)
 */
void MainWindow::findDesiredChannel() {
	bool found          = false;
	QStringList qlChans = qsDesiredChannel.split(QLatin1String("/"));
	Channel *chan       = Channel::get(Mumble::ROOT_CHANNEL_ID);
	QString str         = QString();
	while (chan && qlChans.count() > 0) {
		QString elem = qlChans.takeFirst().toLower();
		if (elem.isEmpty())
			continue;
		if (str.isNull())
			str = elem;
		else
			str = str + QLatin1String("/") + elem;
		for (Channel *c : chan->qlChannels) {
			if (c->qsName.toLower() == str) {
				str   = QString();
				found = true;
				chan  = c;
				break;
			}
		}
	}
	if (found) {
		if (chan != ClientUser::get(Global::get().uiSession)->cChannel) {
			Global::get().sh->joinChannel(Global::get().uiSession, chan->iId);
		}
		qtvUsers->setCurrentIndex(pmModel->index(chan));
	} else if (Global::get().uiSession) {
		qtvUsers->setCurrentIndex(pmModel->index(ClientUser::get(Global::get().uiSession)->cChannel));
	}
	updateMenuPermissions();
}

void MainWindow::setOnTop(bool top) {
	Qt::WindowFlags wf = windowFlags();
	if (wf.testFlag(Qt::WindowStaysOnTopHint) != top) {
		if (top)
			wf |= Qt::WindowStaysOnTopHint;
		else
			wf &= ~Qt::WindowStaysOnTopHint;
		setWindowFlags(wf);
		show();
	}
}

bool MainWindow::loadState(const bool minimalView, const bool holdLatchUntilShown) {
	// The Qt restoreGeometry and restoreState methods are very fragile and can crash the
	// application. Even providing stateVersion() does not prevent all situations where a
	// stored geometry or state will result in a crash loop.
	// Hence, before trying to restore the state or geometry, we overwrite the current saved
	// ones on disk. This prevents a crash loop as the second execution will have the variables
	// unset. In case restoreGeometry and restoreState does not crash the application, we can
	// save the geometry and state again to disk.
	// See: https://github.com/mumble-voip/mumble/issues/7193

	if (Global::get().s.preventWindowStates || Global::get().preventWindowStatesCLI) {
		qWarning() << "Restoring window state and geometry is blocked by settings latch";
		return false;
	}

	QByteArray geometry;
	QByteArray state;

	if (minimalView) {
		geometry                               = Global::get().s.qbaMinimalViewGeometry;
		state                                  = Global::get().s.qbaMinimalViewState;
		Global::get().s.qbaMinimalViewGeometry = QByteArray();
		Global::get().s.qbaMinimalViewState    = QByteArray();
	} else {
		geometry                              = Global::get().s.qbaMainWindowGeometry;
		state                                 = Global::get().s.qbaMainWindowState;
		Global::get().s.qbaMainWindowGeometry = QByteArray();
		Global::get().s.qbaMainWindowState    = QByteArray();
	}

	// This will remain true permanently, if we crash during restore
	Global::get().s.preventWindowStates = true;
	Global::get().s.save();

	qInfo() << "Trying to restore window state and geometry";

	if (!geometry.isEmpty()) {
		restoreGeometry(geometry);
	}

	const bool restoredLayout = !state.isEmpty() && restoreState(state, stateVersion());

	qInfo() << "Successfully restored window state and geometry";

	if (holdLatchUntilShown) {
		// Returning from restoreState() does not mean the state was safe. For a window that is hidden and about
		// to be maximized or full screen, Qt only lays the restored state out once the window is shown and
		// resized, so a bad state crashes then, after this function. Clearing the latch here would have
		// already saved the state back, and the next start would crash on it again: a crash loop with the
		// latch never set. It is cleared once the window has been shown for a while instead.
		m_windowStateLatchHeld = true;
		return restoredLayout;
	}

	// Write everything back as we did not crash during the restore
	Global::get().s.preventWindowStates = false;
	storeState(minimalView);
	Global::get().s.save();

	return restoredLayout;
}

void MainWindow::releaseWindowStateLatch() {
	if (!m_windowStateLatchHeld) {
		return;
	}

	m_windowStateLatchHeld = false;

	// Write everything back as we did not crash during the restore or the first layout of the window
	Global::get().s.preventWindowStates = false;
	storeState(Global::get().s.bMinimalView);
	Global::get().s.save();

	qInfo() << "Window state and geometry survived the first show";
}

void MainWindow::storeState(const bool minimalView) {
	if (Global::get().s.preventWindowStates || Global::get().preventWindowStatesCLI) {
		return;
	}

	if (minimalView) {
		Global::get().s.qbaMinimalViewGeometry = saveGeometry();
		Global::get().s.qbaMinimalViewState    = saveState(stateVersion());
	} else {
		Global::get().s.qbaMainWindowGeometry = saveGeometry();
		Global::get().s.qbaMainWindowState    = saveState(stateVersion());
	}
}

void MainWindow::setupView(bool toggle_minimize, bool arrangeLayout) {
	bool showit = !Global::get().s.bMinimalView;

	switch (arrangeLayout ? Global::get().s.wlWindowLayout : Settings::LayoutCustom) {
		// Both docks are taken out of the layout before either is put back, in every branch. splitDockWidget()
		// positions one dock relative to another and needs both to actually be in this window's dock areas;
		// handed one that the just-restored layout left floating, or tabbed somewhere it no longer expects,
		// it follows a layout item that is not there. That is a crash inside Qt, not an exception - seen
		// once here as a SIGSEGV in splitDockWidget() reached straight from this function, with the saved
		// layout restored moments earlier. Only the Hybrid branch below removed both; Classic and Stacked
		// removed the log dock and trusted whatever state the chat dock happened to be in.
		case Settings::LayoutClassic:
			removeDockWidget(qdwLog);
			removeDockWidget(qdwChat);
			addDockWidget(Qt::LeftDockWidgetArea, qdwLog);
			qdwLog->show();
			splitDockWidget(qdwLog, qdwChat, Qt::Vertical);
			qdwChat->show();
			break;
		case Settings::LayoutStacked:
			removeDockWidget(qdwLog);
			removeDockWidget(qdwChat);
			addDockWidget(Qt::BottomDockWidgetArea, qdwLog);
			qdwLog->show();
			splitDockWidget(qdwLog, qdwChat, Qt::Vertical);
			qdwChat->show();
			break;
		case Settings::LayoutHybrid:
			removeDockWidget(qdwLog);
			removeDockWidget(qdwChat);
			addDockWidget(Qt::LeftDockWidgetArea, qdwLog);
			qdwLog->show();
			addDockWidget(Qt::BottomDockWidgetArea, qdwChat);
			qdwChat->show();
			break;
		default:
			break;
	}

	updateToolbar(arrangeLayout);

	qteChat->updateGeometry();

	QRect geom = frameGeometry();

	if (toggle_minimize) {
		storeState(showit);
	}

	Qt::WindowFlags f = Qt::Window;
	if (!showit) {
		if (Global::get().s.bHideFrame) {
			f |= Qt::FramelessWindowHint;
		}
	}

	if (Global::get().s.aotbAlwaysOnTop == Settings::OnTopAlways
		|| (Global::get().s.bMinimalView && Global::get().s.aotbAlwaysOnTop == Settings::OnTopInMinimal)
		|| (!Global::get().s.bMinimalView && Global::get().s.aotbAlwaysOnTop == Settings::OnTopInNormal)) {
		f |= Qt::WindowStaysOnTopHint;
	}

	if (!graphicsProxyWidget())
		setWindowFlags(f);

	if (Global::get().s.bShowContextMenuInMenuBar) {
		bool found = false;
		for (QAction *a : menuBar()->actions()) {
			if (a == qmUser->menuAction()) {
				found = true;
				break;
			}
		}

		if (!found) {
			menuBar()->insertMenu(qmConfig->menuAction(), qmUser);
			menuBar()->insertMenu(qmConfig->menuAction(), qmChannel);
		}
	} else {
		menuBar()->removeAction(qmUser->menuAction());
		menuBar()->removeAction(qmChannel->menuAction());
	}

	if (Global::get().s.bEnableDeveloperMenu) {
		bool found = false;
		for (QAction *a : menuBar()->actions()) {
			if (a == qmDeveloper->menuAction()) {
				found = true;
				break;
			}
		}

		if (!found) {
			menuBar()->insertMenu(qmHelp->menuAction(), qmDeveloper);
		}
	} else {
		menuBar()->removeAction(qmDeveloper->menuAction());
	}

	if (toggle_minimize) {
		loadState(!showit);
	} else {
		QRect newgeom = frameGeometry();
		resize(geometry().width() - newgeom.width() + geom.width(),
			   geometry().height() - newgeom.height() + geom.height());
		move(geom.x(), geom.y());
	}


	// Explicitly hide UI elements, if we're entering minimal view
	// Note that showing them again is handled above via restoreState/restoreGeometry calls
	if (!showit) {
		qdwLog->setVisible(false);
		qdwChat->setVisible(false);
		qtIconToolbar->setVisible(false);
	}
	menuBar()->setVisible(showit);

	if (showit) {
		qdwMinimalViewNote->hide();
	} else if (!Global::get().sh) {
		// Show the note, if we're not connected to a server
		qdwMinimalViewNote->show();
	}

	// Display the Transmit Mode Dropdown, if configured to do so, otherwise
	// hide it.
	if (Global::get().s.bShowTransmitModeComboBox) {
		qaTransmitMode->setVisible(true);
		qaTransmitModeSeparator->setVisible(true);
	} else {
		qaTransmitMode->setVisible(false);
		qaTransmitModeSeparator->setVisible(false);
	}

	// If activated show the PTT window
	if (Global::get().s.bShowPTTButtonWindow && Global::get().s.atTransmit == Settings::PushToTalk) {
		if (qwPTTButtonWidget) {
			qwPTTButtonWidget->show();
		} else {
			qwPTTButtonWidget = new PTTButtonWidget();
			qwPTTButtonWidget->show();
			connect(qwPTTButtonWidget, SIGNAL(triggered(bool, QVariant)),
					SLOT(on_PushToTalk_triggered(bool, QVariant)));
		}
	} else {
		if (qwPTTButtonWidget) {
			qwPTTButtonWidget->deleteLater();
			qwPTTButtonWidget = nullptr;
		}
	}
}

void MainWindow::on_qaServerConnect_triggered(bool autoconnect) {
	openServerConnectDialog(autoconnect);
}

void MainWindow::on_Reconnect_timeout() {
	if (Global::get().sh->isRunning()) {
		return;
	}

	if (!m_reconnectSoundBlocker) {
		m_reconnectSoundBlocker = std::make_unique< NotificationSoundBlocker >(Log::MsgType::ServerDisconnected);
	}

	Global::get().l->log(Log::Information, tr("Reconnecting."));
	Global::get().sh->start(QThread::TimeCriticalPriority);
}

void MainWindow::on_qmSelf_aboutToShow() {
	ClientUser *user = ClientUser::get(Global::get().uiSession);

	qaServerTexture->setEnabled(user != nullptr);
	qaSelfComment->setEnabled(user != nullptr);

	qaServerTextureRemove->setEnabled(user && !user->qbaTextureHash.isEmpty());

	qaSelfRegister->setEnabled(user && (user->iId < 0) && !user->qsHash.isEmpty()
							   && (Global::get().pPermissions & (ChanACL::SelfRegister | ChanACL::Write)));
	if (Global::get().sh && Global::get().sh->m_version >= Version::fromComponents(1, 2, 3)) {
		qaSelfPrioritySpeaker->setEnabled(user && Global::get().pPermissions & (ChanACL::Write | ChanACL::MuteDeafen));
		qaSelfPrioritySpeaker->setChecked(user && user->bPrioritySpeaker);
	} else {
		qaSelfPrioritySpeaker->setEnabled(false);
		qaSelfPrioritySpeaker->setChecked(false);
	}
}

void MainWindow::on_qaSelfComment_triggered() {
	openSelfCommentDialog();
}

void MainWindow::on_qaSelfRegister_triggered() {
	selfRegister();
}

void MainWindow::qcbTransmitMode_activated(int index) {
	switch (index) {
		case 0: // Continuous
			setTransmissionMode(Settings::Continuous);
			break;
		case 1: // Voice Activity
			setTransmissionMode(Settings::VAD);
			break;
		case 2: // Push-to-Talk
			setTransmissionMode(Settings::PushToTalk);
			break;
	}
}

void MainWindow::on_qmServer_aboutToShow() {
	qmServer->clear();
	qmServer->addAction(qaServerConnect);
	qmServer->addSeparator();
	qmServer->addAction(qaServerDisconnect);
	qmServer->addAction(qaServerInformation);
	qmServer->addAction(qaServerAddToFavorites);
	qmServer->addAction(qaSearch);
	qmServer->addAction(qaServerTokens);
	qmServer->addAction(qaServerUserList);
	qmServer->addAction(qaServerBanList);
#ifndef Q_OS_MACOS
	// On macOS, the "Quit" action is automatically placed in the application menu
	// by Qt when the QAction's menuRole is set to QAction::QuitRole (see MainWindow.ui).
	// Adding it manually to the "Server" menu would result in duplicate entries.
	// See GitHub issue #7151: Move the Quit button to the "Mumble" application menu on macOS.
	qmServer->addSeparator();
	qmServer->addAction(qaQuit);
#endif

	qaServerBanList->setEnabled(Global::get().pPermissions & (ChanACL::Ban | ChanACL::Write));
	qaServerUserList->setEnabled(Global::get().pPermissions & (ChanACL::Register | ChanACL::Write));
	qaServerInformation->setEnabled(Global::get().uiSession != 0);
	updateFavoriteButton();
	qaServerTokens->setEnabled(Global::get().uiSession != 0);

	if (!qlServerActions.isEmpty()) {
		qmServer->addSeparator();
		for (QAction *a : qlServerActions) {
			qmServer->addAction(a);
		}
	}
}

void MainWindow::on_qaServerDisconnect_triggered() {
	disconnectFromServer();
}

void MainWindow::on_qaServerBanList_triggered() {
	openServerBanListDialog();
}

void MainWindow::on_qaServerUserList_triggered() {
	openServerUserListDialog();
}

void MainWindow::on_qaServerInformation_triggered() {
	openServerInformationDialog();
}

void MainWindow::on_qaServerTexture_triggered() {
	changeServerTexture();
}

void MainWindow::on_qaServerTextureRemove_triggered() {
	removeServerTexture();
}

void MainWindow::on_qaServerTokens_triggered() {
	openServerTokensDialog();
}

void MainWindow::voiceRecorderDialog_finished(int) {
	voiceRecorderDialog->deleteLater();
	voiceRecorderDialog = nullptr;
}

void MainWindow::qmUser_aboutToShow() {
	ClientUser *p = getContextMenuTargets().user;

	const ClientUser *self = ClientUser::get(Global::get().uiSession);
	bool isSelf            = p == self;

	qmUser->clear();

	if (self && p && !isSelf && self->cChannel != p->cChannel) {
		qmUser->addAction(qaUserJoin);
		qmUser->addAction(qaUserMove);
		qmUser->addSeparator();
	}

	if (Global::get().pPermissions & (ChanACL::Kick | ChanACL::Ban | ChanACL::Write))
		qmUser->addAction(qaUserKick);
	if (Global::get().pPermissions & (ChanACL::Ban | ChanACL::Write))
		qmUser->addAction(qaUserBan);
	qmUser->addAction(qaUserMute);
	qmUser->addAction(qaUserDeaf);
	if (Global::get().sh && Global::get().sh->m_version >= Version::fromComponents(1, 2, 3))
		qmUser->addAction(qaUserPrioritySpeaker);
	qmUser->addAction(qaUserLocalMute);
	qmUser->addAction(qaUserLocalIgnore);
	if (Global::get().s.bTTS)
		qmUser->addAction(qaUserLocalIgnoreTTS);

	if (p && !isSelf) {
		qmUser->addSeparator();
		qmUser->addAction(m_localVolumeLabel.get());
		m_userLocalVolumeSlider->setUser(p->uiSession);
		qmUser->addAction(m_userLocalVolumeSlider.get());
		qmUser->addSeparator();
	}

	qmUser->addAction(qaUserLocalNickname);

	if (isSelf)
		qmUser->addAction(qaSelfComment);
	else {
		qmUser->addAction(qaUserCommentView);
		qmUser->addAction(qaUserCommentReset);
		qmUser->addAction(qaUserTextureReset);
	}

	qmUser->addAction(qaUserTextMessage);
	if (Global::get().sh && Global::get().sh->m_version >= Version::fromComponents(1, 2, 2))
		qmUser->addAction(qaUserInformation);

	if (p && (p->iId < 0) && !p->qsHash.isEmpty()
		&& (Global::get().pPermissions & ((isSelf ? ChanACL::SelfRegister : ChanACL::Register) | ChanACL::Write))) {
		qmUser->addSeparator();
		qmUser->addAction(qaUserRegister);
	}

	if (p && !p->qsHash.isEmpty() && (!p->qsFriendName.isEmpty() || (p->uiSession != Global::get().uiSession))) {
		qmUser->addSeparator();
		if (p->qsFriendName.isEmpty())
			qmUser->addAction(qaUserFriendAdd);
		else {
			if (p->qsFriendName != p->qsName)
				qmUser->addAction(qaUserFriendUpdate);
			qmUser->addAction(qaUserFriendRemove);
		}
	}

	if (isSelf) {
		qmUser->addSeparator();
		qmUser->addAction(qaAudioMute);
		qmUser->addAction(qaAudioDeaf);
	}

#ifndef Q_OS_MAC
	if (Global::get().s.bMinimalView) {
		qmUser->addSeparator();
		qmUser->addMenu(qmServer);
		qmUser->addMenu(qmSelf);
		qmUser->addMenu(qmConfig);
		qmUser->addMenu(qmHelp);
	}
#endif

	if (!qlUserActions.isEmpty()) {
		qmUser->addSeparator();
		for (QAction *a : qlUserActions) {
			qmUser->addAction(a);
		}
	}

	if (!p) {
		qaUserKick->setEnabled(false);
		qaUserBan->setEnabled(false);
		qaUserTextMessage->setEnabled(false);
		qaUserLocalNickname->setEnabled(false);
		qaUserLocalMute->setEnabled(false);
		qaUserLocalIgnore->setEnabled(false);
		qaUserLocalIgnoreTTS->setEnabled(false);
		qaUserCommentReset->setEnabled(false);
		qaUserTextureReset->setEnabled(false);
		qaUserCommentView->setEnabled(false);
	} else {
		qaUserKick->setEnabled(!isSelf);
		qaUserBan->setEnabled(!isSelf);
		qaUserTextMessage->setEnabled(true);
		qaUserLocalNickname->setEnabled(!isSelf);
		qaUserLocalMute->setEnabled(!isSelf);
		qaUserLocalIgnore->setEnabled(!isSelf);
		qaUserLocalIgnoreTTS->setEnabled(!isSelf);
		// If the server's version is less than 1.4.0 it won't support the new permission to reset a comment/avatar, so
		// fall back to the old method
		if (Global::get().sh->m_version < Version::fromComponents(1, 4, 0)) {
			qaUserCommentReset->setEnabled(!p->qbaCommentHash.isEmpty()
										   && (Global::get().pPermissions & (ChanACL::Move | ChanACL::Write)));
			qaUserTextureReset->setEnabled(!p->qbaTextureHash.isEmpty()
										   && (Global::get().pPermissions & (ChanACL::Move | ChanACL::Write)));
		} else {
			qaUserCommentReset->setEnabled(
				!p->qbaCommentHash.isEmpty()
				&& (Global::get().pPermissions & (ChanACL::ResetUserContent | ChanACL::Write)));
			qaUserTextureReset->setEnabled(
				!p->qbaTextureHash.isEmpty()
				&& (Global::get().pPermissions & (ChanACL::ResetUserContent | ChanACL::Write)));
		}
		qaUserCommentView->setEnabled(!p->qbaCommentHash.isEmpty());

		qaUserMute->setChecked(p->bMute || p->bSuppress);
		qaUserDeaf->setChecked(p->bDeaf);
		qaUserPrioritySpeaker->setChecked(p->bPrioritySpeaker);
		qaUserLocalMute->setChecked(p->bLocalMute);
		qaUserLocalIgnore->setChecked(p->bLocalIgnore);
		qaUserLocalIgnoreTTS->setChecked(p->bLocalIgnoreTTS);
	}
	updateMenuPermissions();
}

void MainWindow::qmListener_aboutToShow() {
	ClientUser *p = getContextMenuTargets().user;

	bool self = p && (p->uiSession == Global::get().uiSession);

	qmListener->clear();

	if (self) {
		qmListener->addAction(m_localVolumeLabel.get());
		Channel *channel = getContextMenuChannel();
		if (channel) {
			m_listenerVolumeSlider->setListenedChannel(*channel);
			qmListener->addAction(m_listenerVolumeSlider.get());
			qmListener->addSeparator();
		}

		if (cContextChannel) {
			qmListener->addAction(qaChannelListen);
			qaChannelListen->setChecked(
				Global::get().channelListenerManager->isListening(Global::get().uiSession, cContextChannel->iId));
		}
	} else {
		qmListener->addAction(qaEmpty);
	}
}

void MainWindow::on_qaUserMute_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p)
		return;

	MumbleProto::UserState mpus;
	mpus.set_session(p->uiSession);
	if (p->bMute || p->bSuppress) {
		if (p->bMute)
			mpus.set_mute(false);
		if (p->bSuppress)
			mpus.set_suppress(false);
	} else {
		mpus.set_mute(true);
	}
	Global::get().sh->sendMessage(mpus);
}

void MainWindow::on_qaUserLocalMute_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p) {
		return;
	}

	bool muted = qaUserLocalMute->isChecked();

	p->setLocalMute(muted);
	if (!p->qsHash.isEmpty()) {
		Global::get().db->setLocalMuted(p->qsHash, muted);
	} else {
		logChangeNotPermanent(QObject::tr("Local Mute"), p);
	}
}

void MainWindow::on_qaUserLocalIgnore_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p) {
		return;
	}

	bool ignored = qaUserLocalIgnore->isChecked();

	p->setLocalIgnore(ignored);
	if (!p->qsHash.isEmpty()) {
		Global::get().db->setLocalIgnored(p->qsHash, ignored);
	} else {
		logChangeNotPermanent(QObject::tr("Ignore Messages"), p);
	}
}

void MainWindow::on_qaUserLocalIgnoreTTS_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p) {
		return;
	}

	bool ignoredTTS = qaUserLocalIgnoreTTS->isChecked();

	p->setLocalIgnoreTTS(ignoredTTS);
	if (!p->qsHash.isEmpty()) {
		Global::get().db->setLocalIgnoredTTS(p->qsHash, ignoredTTS);
	} else {
		logChangeNotPermanent(QObject::tr("Disable Text-To-Speech"), p);
	}
}

void MainWindow::on_qaUserDeaf_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p)
		return;

	MumbleProto::UserState mpus;
	mpus.set_session(p->uiSession);
	mpus.set_deaf(!p->bDeaf);
	Global::get().sh->sendMessage(mpus);
}

void MainWindow::on_qaSelfPrioritySpeaker_triggered() {
	toggleSelfPrioritySpeaker();
}

void MainWindow::on_qaUserPrioritySpeaker_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p)
		return;

	MumbleProto::UserState mpus;
	mpus.set_session(p->uiSession);
	mpus.set_priority_speaker(!p->bPrioritySpeaker);
	Global::get().sh->sendMessage(mpus);
}

void MainWindow::on_qaUserRegister_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p)
		return;

	unsigned int session = p->uiSession;

	QMessageBox::StandardButton result;

	if (session == Global::get().uiSession)
		result = QMessageBox::question(
			this, tr("Register yourself as %1").arg(p->qsName),
			tr("<p>You are about to register yourself on this server. This action cannot be undone, and your username "
			   "cannot be changed once this is done. You will forever be known as '%1' on this server.</p><p>Are you "
			   "sure you want to register yourself?</p>")
				.arg(p->qsName.toHtmlEscaped()),
			QMessageBox::Yes | QMessageBox::No);
	else
		result = QMessageBox::question(
			this, tr("Register user %1").arg(p->qsName),
			tr("<p>You are about to register %1 on the server. This action cannot be undone, the username cannot be "
			   "changed, and as a registered user, %1 will have access to the server even if you change the server "
			   "password.</p><p>From this point on, %1 will be authenticated with the certificate currently in "
			   "use.</p><p>Are you sure you want to register %1?</p>")
				.arg(p->qsName.toHtmlEscaped()),
			QMessageBox::Yes | QMessageBox::No);

	if (result == QMessageBox::Yes) {
		p = ClientUser::get(session);
		if (!p)
			return;
		Global::get().sh->registerUser(p->uiSession);
	}
}

void MainWindow::on_qaUserFriendAdd_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p)
		return;

	Global::get().db->addFriend(p->qsName, p->qsHash);
	pmModel->setFriendName(p, p->qsName);
}

void MainWindow::on_qaUserFriendUpdate_triggered() {
	on_qaUserFriendAdd_triggered();
}

void MainWindow::on_qaUserFriendRemove_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p)
		return;

	Global::get().db->removeFriend(p->qsHash);
	pmModel->setFriendName(p, QString());
}

void MainWindow::on_qaUserKick_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p) {
		return;
	}

	unsigned int session = p->uiSession;

	bool ok;
	QString reason = QInputDialog::getText(this, tr("Kicking user %1").arg(p->qsName), tr("Enter reason"),
										   QLineEdit::Normal, QString(), &ok);

	p = ClientUser::get(session);
	if (!p) {
		return;
	}

	if (ok) {
		Global::get().sh->kickUser(p->uiSession, reason);
	}
}

void MainWindow::on_qaUserBan_triggered() {
	ClientUser *p = getContextMenuUser();
	if (!p) {
		return;
	}

	BanDialog *banDialog = new BanDialog(*p, this);
	banDialog->show();
}

void MainWindow::on_qaUserTextMessage_triggered() {
	ClientUser *p = getContextMenuUser();

	if (!p)
		return;

	openTextMessageDialog(p);
}

void MainWindow::openTextMessageDialog(ClientUser *p) {
	unsigned int session = p->uiSession;

	::TextMessage *texm = new ::TextMessage(this, tr("Sending message to %1").arg(p->qsName));
	int res             = texm->exec();

	// Try to get find the user using the session id.
	// This will return nullptr if the user disconnected while typing the message.
	p = ClientUser::get(session);

	if (p && (res == QDialog::Accepted)) {
		QString msg = texm->message();

		if (!msg.isEmpty()) {
			Global::get().sh->sendUserTextMessage(p->uiSession, msg);
			Global::get().l->log(Log::TextMessage,
								 tr("To %1: %2").arg(Log::formatClientUser(p, Log::Target), texm->message()),
								 tr("Message to %1").arg(p->qsName), true);
		}
	}
	delete texm;
}

void MainWindow::on_qaUserLocalNickname_triggered() {
	ClientUser *p = getContextMenuUser();

	if (!p)
		return;

	openUserLocalNicknameDialog(*p);
}

void MainWindow::openUserLocalNicknameDialog(const ClientUser &p) {
	unsigned int session = p.uiSession;
	UserLocalNicknameDialog::present(session, qmUserNicknameTracker, this);
}

void MainWindow::on_qaUserCommentView_triggered() {
	ClientUser *p = getContextMenuUser();
	// This has to be done here because UserModel could've set it.
	cuContextUser.clear();

	if (!p)
		return;

	if (!p->qbaCommentHash.isEmpty() && p->qsComment.isEmpty()) {
		p->qsComment = QString::fromUtf8(Global::get().db->blob(p->qbaCommentHash));
		if (p->qsComment.isEmpty()) {
			pmModel->uiSessionComment = ~(p->uiSession);
			MumbleProto::RequestBlob mprb;
			mprb.add_session_comment(p->uiSession);
			Global::get().sh->sendMessage(mprb);
			return;
		}
	}

	pmModel->seenComment(pmModel->index(p));

	::TextMessage *texm = new ::TextMessage(this, tr("View comment on user %1").arg(p->qsName));

	texm->rteMessage->setText(p->qsComment, true);
	texm->setAttribute(Qt::WA_DeleteOnClose, true);
	texm->show();
}

void MainWindow::on_qaUserCommentReset_triggered() {
	ClientUser *p = getContextMenuUser();

	if (!p)
		return;

	unsigned int session = p->uiSession;

	int ret = QMessageBox::question(
		this, QLatin1String("Mumble"),
		tr("Are you sure you want to reset the comment of user %1?").arg(p->qsName.toHtmlEscaped()), QMessageBox::Yes,
		QMessageBox::No);
	if (ret == QMessageBox::Yes) {
		Global::get().sh->setUserComment(session, QString());
	}
}

void MainWindow::on_qaUserTextureReset_triggered() {
	ClientUser *p = getContextMenuUser();

	if (!p)
		return;

	unsigned int session = p->uiSession;

	int ret = QMessageBox::question(
		this, QLatin1String("Mumble"),
		tr("Are you sure you want to reset the avatar of user %1?").arg(p->qsName.toHtmlEscaped()), QMessageBox::Yes,
		QMessageBox::No);
	if (ret == QMessageBox::Yes) {
		Global::get().sh->setUserTexture(session, QByteArray());
	}
}

void MainWindow::on_qaUserInformation_triggered() {
	ClientUser *p = getContextMenuUser();

	if (!p)
		return;

	Global::get().sh->requestUserStats(p->uiSession, false);
}

void MainWindow::on_qaQuit_triggered() {
	forceQuit = true;
	this->close();
}

void MainWindow::sendChatbarText(QString qsText, bool plainText) {
	if (plainText) {
		// Escape HTML, unify line endings, then convert spaces to non-breaking ones to prevent multiple
		// simultaneous ones from being collapsed into one (as a normal HTML renderer does).
		qsText = qsText.toHtmlEscaped()
					 .replace("\r\n", "\n")
					 .replace("\r", "\n")
					 .replace("\n", "<br>")
					 .replace(" ", "&nbsp;");
	} else {
		// Markdown::markdownToHTML also takes care of replacing line breaks (\n) with the respective
		// HTML code <br/>. Therefore if Markdown support is ever going to be removed from this
		// function, this job has to be done explicitly as otherwise line breaks won't be shown on
		// the receiving end of this text message.
		qsText = Markdown::markdownToHTML(qsText);
	}

	sendChatbarMessage(qsText);

	qteChat->clear();
}

void MainWindow::sendChatbarMessage(QString qsMessage) {
	if (Global::get().uiSession == 0)
		return; // Check if text & connection is available

	ClientUser *p = pmModel->getUser(qtvUsers->currentIndex());
	Channel *c    = pmModel->getChannel(qtvUsers->currentIndex());

	if (!Global::get().s.bChatBarUseSelection || !p || p->uiSession == Global::get().uiSession) {
		// Channel message
		if (!Global::get().s.bChatBarUseSelection || !c) // If no channel selected fallback to current one
			c = ClientUser::get(Global::get().uiSession)->cChannel;

		Global::get().sh->sendChannelTextMessage(c->iId, qsMessage, false);
		Global::get().l->log(Log::TextMessage, tr("To %1: %2").arg(Log::formatChannel(c), qsMessage),
							 tr("Message to channel %1").arg(c->qsName), true);
	} else {
		// User message
		Global::get().sh->sendUserTextMessage(p->uiSession, qsMessage);
		Global::get().l->log(Log::TextMessage, tr("To %1: %2").arg(Log::formatClientUser(p, Log::Target), qsMessage),
							 tr("Message to %1").arg(p->qsName), true);
	}
}

/// Handles Backtab/Shift-Tab for qteChat, which allows
/// users to move focus to the previous widget in
/// MainWindow.
void MainWindow::on_qteChat_backtabPressed() {
	focusPreviousChild();
}

void MainWindow::on_qteChat_ctrlSpacePressed() {
	autocompleteUsername();
}

void MainWindow::on_qteChat_tabPressed() {
	// Only autocomplete the username, if the user entered text starts with a "@".
	// Otherwise TAB should be reserved for accessible keyboard navigation.
	QString currentText = qteChat->toPlainText();
	if (currentText.startsWith("@")) {
		currentText.remove(0, 1);

		qteChat->clear();
		QTextCursor tc = qteChat->textCursor();
		tc.insertText(currentText);
		qteChat->setTextCursor(tc);

		autocompleteUsername();
		return;
	}

	focusNextMainWidget();
}

void MainWindow::autocompleteUsername() {
	unsigned int res = qteChat->completeAtCursor();
	if (res == 0) {
		return;
	}
	qtvUsers->setCurrentIndex(pmModel->index(ClientUser::get(res)));
}

void MainWindow::on_qmConfig_aboutToShow() {
	// Don't remove the config, as that messes up OSX.
	for (QAction *a : qmConfig->actions()) {
		if (a != qaConfigDialog) {
			qmConfig->removeAction(a);
		}
	}
	qmConfig->addAction(qaAudioWizard);

	// Added here rather than once at construction, because the loop above removes everything on every
	// show. Adding it in setupGui() - which is what used to happen - meant the entry was gone before the
	// window was ever on screen, so the only way to reach the video wizard was the first-run prompt, and
	// that fires once and only when a camera is already plugged in.
	if (m_videoWizardAction) {
		qmConfig->addAction(m_videoWizardAction);
	}

	qmConfig->addAction(qaConfigCert);
	qmConfig->addSeparator();
	qaAudioTTS->setChecked(Global::get().s.bTTS);
	qmConfig->addAction(qaAudioTTS);
	qmConfig->addSeparator();
	qmConfig->addAction(qaConfigMinimal);
	qmConfig->addAction(qaFilterToggle);

	qaTalkingUIToggle->setChecked(Global::get().talkingUI && Global::get().talkingUI->isVisible());

	qmConfig->addAction(qaTalkingUIToggle);
	if (Global::get().s.bMinimalView)
		qmConfig->addAction(qaConfigHideFrame);

	// The panel's title bar has a close button, and closing it used to be a one-way door: the dock is
	// only re-shown when the sender count crosses from zero, so a user who closed it while anybody was
	// sharing had no way back - and if they closed it while sharing themselves, their own preview, their
	// watcher count and the list of who is watching went with it.
	if (m_videoDock) {
		QAction *toggle = m_videoDock->toggleViewAction();
		toggle->setText(tr("&Video Panel"));
		toggle->setStatusTip(tr("Show or hide the video panel"));
		qmConfig->addAction(toggle);
	}

	// Last in the menu, after the Talking UI.
	qaConfigHideOthersVideo->setChecked(Global::get().s.bHideOthersVideo);

	if (m_videoGrid) {
		m_videoGrid->setRemoteVideoHidden(Global::get().s.bHideOthersVideo);
	}
	qmConfig->addAction(qaConfigHideOthersVideo);
}

void MainWindow::qmChannel_aboutToShow() {
	Channel *c = getContextMenuTargets().channel;

	qmChannel->clear();

	if (c && c->iId != ClientUser::get(Global::get().uiSession)->cChannel->iId) {
		qmChannel->addAction(qaChannelJoin);
	}

	if (c && Global::get().sh && Global::get().sh->m_version >= Version::fromComponents(1, 4, 0)) {
		// If the server's version is less than 1.4, the listening feature is not supported yet
		// and thus it doesn't make sense to show the action for it
		qmChannel->addAction(qaChannelListen);
		qaChannelListen->setChecked(Global::get().channelListenerManager->isListening(Global::get().uiSession, c->iId));
	}

	qmChannel->addSeparator();

	qmChannel->addAction(qaChannelAdd);
	qmChannel->addAction(qaChannelACL);
	qmChannel->addAction(qaChannelRemove);
	qmChannel->addSeparator();
	qmChannel->addAction(qaChannelLink);
	qmChannel->addAction(qaChannelUnlink);
	qmChannel->addAction(qaChannelUnlinkAll);
	qmChannel->addSeparator();
	qmChannel->addAction(qaChannelCopyURL);
	qmChannel->addAction(qaChannelSendMessage);

	// hiding the root is nonsense
	if (c && c->cParent) {
		qmChannel->addSeparator();
		qmChannel->addAction(qaChannelHide);
		qmChannel->addAction(qaChannelPin);
	}

#ifndef Q_OS_MAC
	if (Global::get().s.bMinimalView) {
		qmChannel->addSeparator();
		qmChannel->addMenu(qmServer);
		qmChannel->addMenu(qmSelf);
		qmChannel->addMenu(qmConfig);
		qmChannel->addMenu(qmHelp);
	}
#endif

	if (!qlChannelActions.isEmpty()) {
		qmChannel->addSeparator();
		for (QAction *a : qlChannelActions) {
			qmChannel->addAction(a);
		}
	}

	bool add, remove, acl, link, unlink, unlinkall, msg;
	add = remove = acl = link = unlink = unlinkall = msg = false;

	if (Global::get().uiSession != 0) {
		add = true;
		acl = true;
		msg = true;

		Channel *home = ClientUser::get(Global::get().uiSession)->cChannel;

		if (c && c->iId != 0) {
			remove = true;
		}
		if (!c) {
			c = Channel::get(Mumble::ROOT_CHANNEL_ID);
		}
		unlinkall = (home->qhLinks.count() > 0);
		if (home != c) {
			if (c->allLinks().contains(home)) {
				unlink = true;
			} else {
				link = true;
			}
		}
	}

	if (c) {
		qaChannelHide->setChecked(c->m_filterMode == ChannelFilterMode::HIDE);
		qaChannelPin->setChecked(c->m_filterMode == ChannelFilterMode::PIN);
	}

	qaChannelAdd->setEnabled(add);
	qaChannelRemove->setEnabled(remove);
	qaChannelACL->setEnabled(acl);
	qaChannelLink->setEnabled(link);
	qaChannelUnlink->setEnabled(unlink);
	qaChannelUnlinkAll->setEnabled(unlinkall);
	qaChannelSendMessage->setEnabled(msg);
	updateMenuPermissions();
}

void MainWindow::on_qaChannelJoin_triggered() {
	Channel *c = getContextMenuChannel();

	if (c) {
		Global::get().sh->joinChannel(Global::get().uiSession, c->iId);
	}
}

void MainWindow::on_qaUserJoin_triggered() {
	const ClientUser *user = getContextMenuUser();

	if (user) {
		const Channel *channel = user->cChannel;

		if (channel) {
			Global::get().sh->joinChannel(Global::get().uiSession, channel->iId);
		}
	}
}

void MainWindow::on_qaUserMove_triggered() {
	const ClientUser *user = getContextMenuUser();

	if (user) {
		const Channel *channel = ClientUser::get(Global::get().uiSession)->cChannel;

		if (channel) {
			Global::get().sh->joinChannel(user->uiSession, channel->iId);
		}
	}
}

void MainWindow::on_qaChannelListen_triggered() {
	Channel *c = getContextMenuChannel();

	if (c) {
		if (qaChannelListen->isChecked()) {
			Global::get().sh->startListeningToChannel(c->iId);
		} else {
			Global::get().sh->stopListeningToChannel(c->iId);
		}
	}
}

void MainWindow::on_qaChannelHide_triggered() {
	Channel *c = getContextMenuChannel();

	if (c) {
		UserModel *um = static_cast< UserModel * >(qtvUsers->model());
		if (qaChannelHide->isChecked()) {
			c->setFilterMode(ChannelFilterMode::HIDE);
		} else {
			c->setFilterMode(ChannelFilterMode::NORMAL);
		}
		um->forceVisualUpdate(c);
	}
}

void MainWindow::on_qaChannelPin_triggered() {
	Channel *c = getContextMenuChannel();

	if (c) {
		UserModel *um = static_cast< UserModel * >(qtvUsers->model());
		if (qaChannelPin->isChecked()) {
			c->setFilterMode(ChannelFilterMode::PIN);
		} else {
			c->setFilterMode(ChannelFilterMode::NORMAL);
		}
		um->forceVisualUpdate(c);
	}
}

void MainWindow::on_qaChannelAdd_triggered() {
	Channel *c = getContextMenuChannel();
	if (aclEdit) {
		aclEdit->reject();
		delete aclEdit;
		aclEdit = nullptr;
	}

	aclEdit = new ACLEditor(c ? c->iId : 0, this);
	if (c && (c->uiPermissions & ChanACL::Cached) && !(c->uiPermissions & (ChanACL::Write | ChanACL::MakeChannel))) {
		aclEdit->qcbChannelTemporary->setEnabled(false);
		aclEdit->qcbChannelTemporary->setChecked(true);
	}

	aclEdit->show();
}

void MainWindow::on_qaChannelRemove_triggered() {
	int ret;
	Channel *c = getContextMenuChannel();
	if (!c)
		return;

	unsigned int id = c->iId;

	ret = QMessageBox::question(
		this, QLatin1String("Mumble"),
		tr("Are you sure you want to delete %1 and all its sub-channels?").arg(c->qsName.toHtmlEscaped()),
		QMessageBox::Yes, QMessageBox::No);

	c = Channel::get(id);
	if (!c)
		return;

	if (ret == QMessageBox::Yes) {
		Global::get().sh->removeChannel(c->iId);
	}
}

void MainWindow::on_qaChannelACL_triggered() {
	Channel *c = getContextMenuChannel();
	if (!c)
		c = Channel::get(Mumble::ROOT_CHANNEL_ID);
	unsigned int id = c->iId;

	if (!c->qbaDescHash.isEmpty() && c->qsDesc.isEmpty()) {
		c->qsDesc = QString::fromUtf8(Global::get().db->blob(c->qbaDescHash));
		if (c->qsDesc.isEmpty()) {
			MumbleProto::RequestBlob mprb;
			mprb.add_channel_description(id);
			Global::get().sh->sendMessage(mprb);
		}
	}

	Global::get().sh->requestACL(id);

	if (aclEdit) {
		aclEdit->reject();
		delete aclEdit;
		aclEdit = nullptr;
	}
}

void MainWindow::on_qaChannelLink_triggered() {
	Channel *c = ClientUser::get(Global::get().uiSession)->cChannel;
	Channel *l = getContextMenuChannel();
	if (!l)
		l = Channel::get(Mumble::ROOT_CHANNEL_ID);

	Global::get().sh->addChannelLink(c->iId, l->iId);
}

void MainWindow::on_qaChannelUnlink_triggered() {
	Channel *c = ClientUser::get(Global::get().uiSession)->cChannel;
	Channel *l = getContextMenuChannel();
	if (!l)
		l = Channel::get(Mumble::ROOT_CHANNEL_ID);

	Global::get().sh->removeChannelLink(c->iId, l->iId);
}

void MainWindow::on_qaChannelUnlinkAll_triggered() {
	Channel *c = ClientUser::get(Global::get().uiSession)->cChannel;

	MumbleProto::ChannelState mpcs;
	mpcs.set_channel_id(c->iId);
	for (Channel *l : c->qsPermLinks) {
		mpcs.add_links_remove(l->iId);
	}
	Global::get().sh->sendMessage(mpcs);
}

void MainWindow::on_qaChannelSendMessage_triggered() {
	Channel *c = getContextMenuChannel();

	if (!c)
		return;

	unsigned int id = c->iId;

	::TextMessage *texm = new ::TextMessage(this, tr("Sending message to channel %1").arg(c->qsName), true);
	int res             = texm->exec();

	c = Channel::get(id);

	if (c && (res == QDialog::Accepted)) {
		Global::get().sh->sendChannelTextMessage(id, texm->message(), texm->bTreeMessage);

		if (texm->bTreeMessage)
			Global::get().l->log(Log::TextMessage, tr("To %1 (Tree): %2").arg(Log::formatChannel(c), texm->message()),
								 tr("Message to tree %1").arg(c->qsName), true);
		else
			Global::get().l->log(Log::TextMessage, tr("To %1: %2").arg(Log::formatChannel(c), texm->message()),
								 tr("Message to channel %1").arg(c->qsName), true);
	}
	delete texm;
}

void MainWindow::on_qaChannelCopyURL_triggered() {
	Channel *c = getContextMenuChannel();
	QString host, uname, pw, channel;
	unsigned short port;

	if (!c)
		return;

	Global::get().sh->getConnectionInfo(host, port, uname, pw);
	// walk back up the channel list to build the URL.
	while (c->cParent) {
		channel.prepend(c->qsName);
		channel.prepend(QLatin1String("/"));
		c = c->cParent;
	}

	QApplication::clipboard()->setMimeData(ServerItem::toMimeData(c->qsName, host, port, channel),
										   QClipboard::Clipboard);
}

/**
 * This function updates the UI according to the permission of the user in the current channel.
 * If possible the permissions are fetched from a cache. Otherwise they are requested by the server
 * via a PermissionQuery call (whose reply updates the cache and calls this function again).
 * @see MainWindow::msgPermissionQuery(const MumbleProto::PermissionQuery &msg)
 */
void MainWindow::updateMenuPermissions() {
	ContextMenuTarget target = getContextMenuTargets();

	ChanACL::Permissions p =
		target.channel ? static_cast< ChanACL::Permissions >(target.channel->uiPermissions) : ChanACL::None;

	if (target.channel && !p) {
		Global::get().sh->requestChannelPermissions(target.channel->iId);
		if (target.channel->iId == 0)
			p = Global::get().pPermissions;
		else
			p = ChanACL::All;

		target.channel->uiPermissions = p;
	}

	ClientUser *user           = Global::get().uiSession ? ClientUser::get(Global::get().uiSession) : nullptr;
	Channel *homec             = user ? user->cChannel : nullptr;
	ChanACL::Permissions homep = homec ? static_cast< ChanACL::Permissions >(homec->uiPermissions) : ChanACL::None;
	bool isCurrentChannel      = target.channel && homec == target.channel;

	if (homec && !homep) {
		Global::get().sh->requestChannelPermissions(homec->iId);
		if (homec->iId == 0)
			homep = Global::get().pPermissions;
		else
			homep = ChanACL::All;

		homec->uiPermissions = homep;
	}

	if (target.user) {
		qaUserMute->setEnabled(p & (ChanACL::Write | ChanACL::MuteDeafen)
							   && ((target.user != user) || target.user->bMute || target.user->bSuppress));
		qaUserDeaf->setEnabled(p & (ChanACL::Write | ChanACL::MuteDeafen)
							   && ((target.user != user) || target.user->bDeaf));
		qaUserPrioritySpeaker->setEnabled(p & (ChanACL::Write | ChanACL::MuteDeafen));
		qaUserTextMessage->setEnabled(p & (ChanACL::Write | ChanACL::TextMessage));
		qaUserInformation->setEnabled((Global::get().pPermissions & (ChanACL::Write | ChanACL::Register))
									  || (p & (ChanACL::Write | ChanACL::Enter)) || (target.user == user));
	} else {
		qaUserMute->setEnabled(false);
		qaUserDeaf->setEnabled(false);
		qaUserPrioritySpeaker->setEnabled(false);
		qaUserTextMessage->setEnabled(false);
		qaUserInformation->setEnabled(false);
	}

	qaChannelJoin->setEnabled(p & (ChanACL::Write | ChanACL::Enter));

	qaChannelAdd->setEnabled(p & (ChanACL::Write | ChanACL::MakeChannel | ChanACL::MakeTempChannel));
	qaChannelRemove->setEnabled(p & ChanACL::Write);
	qaChannelACL->setEnabled((p & ChanACL::Write) || (Global::get().pPermissions & ChanACL::Write));

	qaChannelLink->setEnabled(!isCurrentChannel && (p & (ChanACL::Write | ChanACL::LinkChannel))
							  && (homep & (ChanACL::Write | ChanACL::LinkChannel)));
	qaChannelUnlink->setEnabled(
		!isCurrentChannel
		&& ((p & (ChanACL::Write | ChanACL::LinkChannel)) || (homep & (ChanACL::Write | ChanACL::LinkChannel))));
	qaChannelUnlinkAll->setEnabled(p & (ChanACL::Write | ChanACL::LinkChannel));
	qaChannelCopyURL->setEnabled(target.channel);
	qaChannelSendMessage->setEnabled(p & (ChanACL::Write | ChanACL::TextMessage));
	qaChannelHide->setEnabled(target.channel);
	qaChannelPin->setEnabled(target.channel);

	bool chatBarEnabled = false;
	if (Global::get().uiSession) {
		if (Global::get().s.bChatBarUseSelection && (target.channel || target.user)) {
			chatBarEnabled = p & (ChanACL::Write | ChanACL::TextMessage);
		} else if (homec) {
			chatBarEnabled = homep & (ChanACL::Write | ChanACL::TextMessage);
		}
	}
	qteChat->setEnabled(chatBarEnabled);
}

void MainWindow::userStateChanged() {
	emit talkingStatusChanged();

	ClientUser *user = ClientUser::get(Global::get().uiSession);
	if (!user) {
		Global::get().bAttenuateOthers              = false;
		Global::get().prioritySpeakerActiveOverride = false;

		return;
	}

	switch (user->tsState) {
		case Settings::Talking:
		case Settings::Whispering:
		case Settings::Shouting:
			Global::get().bAttenuateOthers = Global::get().s.bAttenuateOthersOnTalk;

			Global::get().prioritySpeakerActiveOverride =
				Global::get().s.bAttenuateUsersOnPrioritySpeak && user->bPrioritySpeaker;

			break;
		case Settings::Passive:
		case Settings::MutedTalking:
		default:
			Global::get().bAttenuateOthers              = false;
			Global::get().prioritySpeakerActiveOverride = false;
			break;
	}
}

void MainWindow::on_channelStateChanged(Channel *channel, bool forceUpdateTree) {
	if (channel == pmModel->getChannel(qtvUsers->currentIndex())) {
		updateChatBar();
	}

	if (forceUpdateTree) {
		pmModel->forceVisualUpdate();
	}
}

void MainWindow::on_qaAudioReset_triggered() {
	AudioInputPtr ai = Global::get().ai;
	if (ai)
		ai->bResetProcessor = true;
}

void MainWindow::on_qaFilterToggle_triggered() {
	Global::get().s.bFilterActive = qaFilterToggle->isChecked();
	if (!Global::get().s.bFilterActive) {
		qtvUsers->setAccessibleName(tr("Channels and users"));
	} else {
		qtvUsers->setAccessibleName(tr("Filtered channels and users"));
	}
	updateUserModel();
}

void MainWindow::on_qaAudioMute_triggered() {
	if (Global::get().bInAudioWizard) {
		qaAudioMute->setChecked(!qaAudioMute->isChecked());
		return;
	}

	AudioInputPtr ai = Global::get().ai;
	if (ai)
		ai->tIdle.restart();

	Global::get().s.bMute = qaAudioMute->isChecked();

	if (!Global::get().s.bMute && Global::get().s.bDeaf) {
		Global::get().s.bDeaf = false;
		qaAudioDeaf->setChecked(false);
		Global::get().l->log(Log::SelfUndeaf, tr("Unmuted and undeafened."));
	} else if (!Global::get().s.bMute) {
		Global::get().l->log(Log::SelfUnmute, tr("Unmuted."));
	} else {
		Global::get().l->log(Log::SelfMute, tr("Muted."));
	}

	if (Global::get().sh) {
		Global::get().sh->setSelfMuteDeafState(Global::get().s.bMute, Global::get().s.bDeaf);
	}

	updateAudioToolTips();
	emit talkingStatusChanged();
}

void MainWindow::setAudioMute(bool mute) {
	// Pretend the user pushed the button manually
	qaAudioMute->setChecked(mute);
	qaAudioMute->triggered(mute);
}

void MainWindow::on_qaAudioDeaf_triggered() {
	if (Global::get().bInAudioWizard) {
		qaAudioDeaf->setChecked(!qaAudioDeaf->isChecked());
		return;
	}

	if (!qaAudioDeaf->isChecked() && Global::get().s.unmuteOnUndeaf) {
		qaAudioDeaf->setChecked(true);
		qaAudioMute->setChecked(false);
		on_qaAudioMute_triggered();
		return;
	}

	AudioInputPtr ai = Global::get().ai;
	if (ai)
		ai->tIdle.restart();

	Global::get().s.bDeaf = qaAudioDeaf->isChecked();

	if (Global::get().s.bDeaf && !Global::get().s.bMute) {
		Global::get().s.unmuteOnUndeaf = true;
		Global::get().s.bMute          = true;
		qaAudioMute->setChecked(true);
		Global::get().l->log(Log::SelfDeaf, tr("Muted and deafened."));
	} else if (Global::get().s.bDeaf) {
		Global::get().l->log(Log::SelfDeaf, tr("Deafened."));
		Global::get().s.unmuteOnUndeaf = false;
	} else {
		Global::get().l->log(Log::SelfUndeaf, tr("Undeafened."));
	}

	if (Global::get().sh) {
		Global::get().sh->setSelfMuteDeafState(Global::get().s.bMute, Global::get().s.bDeaf);
	}

	updateAudioToolTips();
	emit talkingStatusChanged();
}

void MainWindow::setAudioDeaf(bool deaf) {
	// Pretend the user pushed the button manually
	qaAudioDeaf->setChecked(deaf);
	qaAudioDeaf->triggered(deaf);
}

void MainWindow::on_qaRecording_triggered() {
	recording();
}

void MainWindow::on_qaAudioTTS_triggered() {
	enableAudioTTS(qaAudioTTS->isChecked());
}

void MainWindow::on_qaAudioStats_triggered() {
	openAudioStatsDialog();
}

void MainWindow::on_qaAudioUnlink_triggered() {
	Global::get().pluginManager->unlinkPositionalData();
}

void MainWindow::on_qaConfigDialog_triggered() {
	openConfigDialog();
}

void MainWindow::on_qaConfigHideOthersVideo_triggered() {
	const bool hide = qaConfigHideOthersVideo->isChecked();

	Global::get().s.bHideOthersVideo = hide;

	if (m_videoGrid) {
		m_videoGrid->setRemoteVideoHidden(hide);
	}
}

void MainWindow::on_qaConfigMinimal_triggered() {
	Global::get().s.bMinimalView = qaConfigMinimal->isChecked();
	updateWindowTitle();
	setupView();
}

void MainWindow::on_qaConfigHideFrame_triggered() {
	Global::get().s.bHideFrame = qaConfigHideFrame->isChecked();
	setupView(false);
}

void MainWindow::on_qaConfigCert_triggered() {
	openCertWizardDialog();
}

void MainWindow::on_qaAudioWizard_triggered() {
	openAudioWizardDialog();
}

void MainWindow::on_qaDeveloperConsole_triggered() {
	Global::get().c->show();
}

void MainWindow::on_qaPositionalAudioViewer_triggered() {
	if (m_paViewer) {
		m_paViewer->raise();
	} else {
		m_paViewer = std::make_unique< PositionalAudioViewer >(this);
		connect(m_paViewer.get(), &PositionalAudioViewer::finished, this, [this]() { m_paViewer.reset(); });
		m_paViewer->show();
	}
}

void MainWindow::on_qaHelpWhatsThis_triggered() {
	QWhatsThis::enterWhatsThisMode();
}

void MainWindow::on_qaHelpAbout_triggered() {
	openAboutDialog();
}

void MainWindow::on_qaHelpAboutQt_triggered() {
	openAboutQtDialog();
}

void MainWindow::on_qaHelpVersionCheck_triggered() {
	versionCheck();
}

void MainWindow::on_gsMuteSelf_down(QVariant v) {
	int val = v.toInt();
	if (((val > 0) && !Global::get().s.bMute) || ((val < 0) && Global::get().s.bMute) || (val == 0)) {
		qaAudioMute->setChecked(!qaAudioMute->isChecked());
		on_qaAudioMute_triggered();
	}
}

void MainWindow::on_gsDeafSelf_down(QVariant v) {
	int val = v.toInt();
	if (((val > 0) && !Global::get().s.bDeaf) || ((val < 0) && Global::get().s.bDeaf) || (val == 0)) {
		qaAudioDeaf->setChecked(!qaAudioDeaf->isChecked());
		on_qaAudioDeaf_triggered();
	}
}

void MainWindow::on_PushToTalk_triggered(bool down, QVariant) {
	Global::get().iPrevTarget = 0;
	if (down) {
		Global::get().uiDoublePush = static_cast< quint64 >(Global::get().tDoublePush.restart().count());
		Global::get().iPushToTalk++;
	} else if (Global::get().iPushToTalk > 0) {
		QTimer::singleShot(static_cast< int >(Global::get().s.pttHold), this, SLOT(pttReleased()));
	}
}

void MainWindow::pttReleased() {
	if (Global::get().iPushToTalk > 0) {
		Global::get().iPushToTalk--;
	}
}

void MainWindow::on_PushToMute_triggered(bool down, QVariant) {
	Global::get().bPushToMute = down;
	updateUserModel();
	emit talkingStatusChanged();
}

void MainWindow::on_VolumeUp_triggered(bool down, QVariant) {
	if (down) {
		float vol = Global::get().s.fVolume + 0.1f;
		if (vol > 2.0f) {
			vol = 2.0f;
		}
		Global::get().s.fVolume = vol;
	}
}

void MainWindow::on_VolumeDown_triggered(bool down, QVariant) {
	if (down) {
		float vol = Global::get().s.fVolume - 0.1f;
		if (vol < 0.0f) {
			vol = 0.0f;
		}
		Global::get().s.fVolume = vol;
	}
}

Channel *MainWindow::mapChannel(int idx) const {
	if (!Global::get().uiSession)
		return nullptr;

	Channel *c = nullptr;

	if (idx < 0) {
		switch (idx) {
			case SHORTCUT_TARGET_ROOT:
				c = Channel::get(Mumble::ROOT_CHANNEL_ID);
				break;
			case SHORTCUT_TARGET_PARENT:
			case SHORTCUT_TARGET_CURRENT:
				c = ClientUser::get(Global::get().uiSession)->cChannel;
				if (idx == SHORTCUT_TARGET_PARENT)
					c = c->cParent;
				break;
			default:
				if (idx <= SHORTCUT_TARGET_PARENT_SUBCHANNEL)
					c = pmModel->getSubChannel(ClientUser::get(Global::get().uiSession)->cChannel->cParent,
											   SHORTCUT_TARGET_PARENT_SUBCHANNEL - idx);
				else
					c = pmModel->getSubChannel(ClientUser::get(Global::get().uiSession)->cChannel,
											   SHORTCUT_TARGET_SUBCHANNEL - idx);
				break;
		}
	} else {
		c = Channel::get(static_cast< unsigned int >(idx));
	}
	return c;
}

void MainWindow::updateTarget() {
	Global::get().iPrevTarget = Global::get().iTarget;

	if (qmCurrentTargets.isEmpty()) {
		Global::get().bCenterPosition = false;
		Global::get().iTarget         = 0;
	} else {
		bool center = false;
		QList< ShortcutTarget > ql;
		for (const ShortcutTarget &st : qmCurrentTargets.keys()) {
			ShortcutTarget nt;
			center               = center || st.bForceCenter;
			nt.bUsers            = st.bUsers;
			nt.bCurrentSelection = st.bCurrentSelection;

			if (nt.bCurrentSelection) {
				Channel *c = pmModel->getSelectedChannel();
				if (c) {
					nt.bUsers    = false;
					nt.iChannel  = static_cast< int >(c->iId);
					nt.bLinks    = st.bLinks;
					nt.bChildren = st.bChildren;

					ql << nt;
				} else {
					ClientUser *user = pmModel->getSelectedUser();

					if (user) {
						nt.bUsers = true;
						nt.qlSessions << user->uiSession;

						ql << nt;
					}
				}
			} else if (st.bUsers) {
				for (const QString &hash : st.qlUsers) {
					ClientUser *p = pmModel->getUser(hash);
					if (p)
						nt.qlSessions.append(p->uiSession);
				}
				if (!nt.qlSessions.isEmpty())
					ql << nt;
			} else {
				Channel *c = mapChannel(st.iChannel);
				if (c) {
					nt.bLinks    = st.bLinks;
					nt.bChildren = st.bChildren;
					nt.iChannel  = static_cast< int >(c->iId);
					nt.qsGroup   = st.qsGroup;
					ql << nt;
				}
			}
		}
		if (ql.isEmpty()) {
			Global::get().iTarget = -1;
		} else {
			++iTargetCounter;

			int idx = qmTargets.value(ql);
			if (idx == 0) {
				// An idx of 0 means that we don't have a mapping for this shortcut yet
				// Thus we'll register it here
				QMap< int, int > qm;
				QMap< int, int >::const_iterator i;
				// We reverse the qmTargetsUse map into qm so that each key becomes a value and vice versa
				for (i = qmTargetUse.constBegin(); i != qmTargetUse.constEnd(); ++i) {
					qm.insert(i.value(), i.key());
				}

				// The reversal and the promise that when iterating over a QMap, the keys will appear sorted
				// leads to us now being able to get the next target ID as the value of the first entry in
				// the map.
				i   = qm.constBegin();
				idx = i.value();



				// Sets up a VoiceTarget (which is identified by the targetID idx) on the server for the given set
				// of ShortcutTargets
				MumbleProto::VoiceTarget mpvt;
				mpvt.set_id(static_cast< unsigned int >(idx));

				for (const ShortcutTarget &st : ql) {
					MumbleProto::VoiceTarget_Target *t = mpvt.add_targets();
					// st.bCurrentSelection has been taken care of at this point already (if it was set) so
					// we don't have to check for that here.
					if (st.bUsers) {
						for (unsigned int uisession : st.qlSessions) {
							t->add_session(uisession);
						}
					} else {
						t->set_channel_id(static_cast< unsigned int >(st.iChannel));
						if (st.bChildren)
							t->set_children(true);
						if (st.bLinks)
							t->set_links(true);
						if (!st.qsGroup.isEmpty())
							t->set_group(u8(st.qsGroup));
					}
				}
				Global::get().sh->sendMessage(mpvt);

				// Store a mapping of the list of ShortcutTargets and the used targetID
				qmTargets.insert(ql, idx);

				// Advance the iteration of qm (which contains the reverse mapping of qmTargetUse) by two.
				// Note that qmTargetUse is first populated in Messages.cpp so we will not overflow the map
				// by this.
				++i;
				++i;

				// Get the target ID for the targetID after next
				int oldidx = i.value();
				if (oldidx) {
					QHash< QList< ShortcutTarget >, int >::iterator mi;
					for (mi = qmTargets.begin(); mi != qmTargets.end(); ++mi) {
						if (mi.value() == oldidx) {
							// If we have used the targetID after next before, we clear the VoiceTarget for that
							// targetID on the server in order to be able to reuse that ID once we need it. We do
							// it 2 steps in advance as to not run into timing problems where the server might
							// receive this clearing message too late for us to recycle the ID.
							qmTargets.erase(mi);

							mpvt.Clear();
							mpvt.set_id(static_cast< unsigned int >(oldidx));
							Global::get().sh->sendMessage(mpvt);

							break;
						}
					}
				}
			}

			// This is where the magic happens. We replace the old value the used targetID was mapped to with
			// iTargetCounter. iTargetCounter is guaranteed to be bigger than any number a targetID is currently
			// mapped to in this map. This causes the mapping for the most recently used targetID to appear last
			// in the qm map the next time this function gets called. This causes targetIDs to be sorted according
			// to the time they have been assigned for the last time so that the targetID that comes last in qm will
			// be the one that has been assigned most recently. This trick turns qmTargetUse (or rather qm) into
			// something similar to a RingBuffer inside this method.
			qmTargetUse.insert(idx, iTargetCounter);
			Global::get().bCenterPosition = center;
			Global::get().iTarget         = idx;
		}
	}
}

void MainWindow::on_gsWhisper_triggered(bool down, QVariant scdata) {
	ShortcutTarget st = scdata.value< ShortcutTarget >();

	if (down) {
		if (gsJoinChannel->active()) {
			if (!st.bUsers) {
				Channel *c = mapChannel(st.iChannel);
				if (c) {
					Global::get().sh->joinChannel(Global::get().uiSession, c->iId);
				}
				return;
			}
		}

		if (gsLinkChannel->active()) {
			if (!st.bUsers) {
				Channel *c = ClientUser::get(Global::get().uiSession)->cChannel;
				Channel *l = mapChannel(st.iChannel);
				if (l) {
					if (c->qsPermLinks.contains(l)) {
						Global::get().sh->removeChannelLink(c->iId, l->iId);
					} else {
						Global::get().sh->addChannelLink(c->iId, l->iId);
					}
				}
				return;
			}
		}

		addTarget(&st);
		updateTarget();

		Global::get().iPushToTalk++;
	} else if (Global::get().iPushToTalk > 0) {
		SignalCurry *fwd = new SignalCurry(scdata, true, this);
		connect(fwd, SIGNAL(called(QVariant)), SLOT(whisperReleased(QVariant)));
		QTimer::singleShot(static_cast< int >(Global::get().s.pttHold), fwd, SLOT(call()));
	}
}

/* Add and remove ShortcutTargets from the qmCurrentTargets Map, which counts
 * the number of push-to-talk events for a given ShortcutTarget.  If this number
 * reaches 0, the ShortcutTarget is removed from qmCurrentTargets.
 */
void MainWindow::addTarget(ShortcutTarget *st) {
	if (qmCurrentTargets.contains(*st))
		qmCurrentTargets[*st] += 1;
	else
		qmCurrentTargets[*st] = 1;
}

void MainWindow::removeTarget(ShortcutTarget *st) {
	if (!qmCurrentTargets.contains(*st))
		return;

	if (qmCurrentTargets[*st] == 1)
		qmCurrentTargets.remove(*st);
	else
		qmCurrentTargets[*st] -= 1;
}

void MainWindow::on_gsCycleTransmitMode_triggered(bool down, QVariant) {
	if (down) {
		QString qsNewMode;

		switch (Global::get().s.atTransmit) {
			case Settings::Continuous:
				setTransmissionMode(Settings::VAD);
				break;
			case Settings::VAD:
				setTransmissionMode(Settings::PushToTalk);
				break;
			case Settings::PushToTalk:
				setTransmissionMode(Settings::Continuous);
				break;
		}
	}
}

void MainWindow::on_gsToggleMainWindowVisibility_triggered(bool down, QVariant) {
	if (down) {
		emit windowVisibilityToggled();
	}
}

void MainWindow::on_gsListenChannel_triggered(bool down, QVariant scdata) {
	ChannelTarget target = scdata.value< ChannelTarget >();
	const Channel *c     = Channel::get(target.channelID);

	if (down && c) {
		if (!Global::get().channelListenerManager->isListening(Global::get().uiSession, c->iId)) {
			Global::get().sh->startListeningToChannel(c->iId);
		} else {
			Global::get().sh->stopListeningToChannel(c->iId);
		}
	}
}

void MainWindow::on_gsTransmitModePushToTalk_triggered(bool down, QVariant) {
	if (down) {
		setTransmissionMode(Settings::PushToTalk);
	}
}

void MainWindow::on_gsTransmitModeContinuous_triggered(bool down, QVariant) {
	if (down) {
		setTransmissionMode(Settings::Continuous);
	}
}

void MainWindow::on_gsTransmitModeVAD_triggered(bool down, QVariant) {
	if (down) {
		setTransmissionMode(Settings::VAD);
	}
}

void MainWindow::on_gsSendTextMessage_triggered(bool down, QVariant scdata) {
	if (!down || !Global::get().sh || !Global::get().sh->isRunning() || Global::get().uiSession == 0) {
		return;
	}

	QString qsText = scdata.toString();
	if (qsText.isEmpty()) {
		return;
	}

	Channel *c = ClientUser::get(Global::get().uiSession)->cChannel;
	Global::get().sh->sendChannelTextMessage(c->iId, qsText, false);
	Global::get().l->log(Log::TextMessage, tr("To %1: %2").arg(Log::formatChannel(c), qsText),
						 tr("Message to channel %1").arg(c->qsName), true);
}

void MainWindow::on_gsSendClipboardTextMessage_triggered(bool down, QVariant) {
	if (!down || (QApplication::clipboard()->text().isEmpty())) {
		return;
	}

	// call sendChatbarMessage() instead of on_gsSendTextMessage_triggered() to handle
	// formatting of the content in the clipboard, i.e., href.
	sendChatbarMessage(QApplication::clipboard()->text());
}

void MainWindow::on_gsToggleTalkingUI_triggered(bool down, QVariant) {
	if (down) {
		qaTalkingUIToggle->trigger();
	}
}

void MainWindow::on_gsToggleSearch_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	toggleSearchDialogVisibility();
}

void MainWindow::on_gsServerConnect_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openServerConnectDialog();
}

void MainWindow::on_gsServerDisconnect_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	disconnectFromServer();
}

void MainWindow::on_gsServerInformation_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openServerInformationDialog();
}

void MainWindow::on_gsServerTokens_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openServerTokensDialog();
}

void MainWindow::on_gsServerUserList_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openServerUserListDialog();
}

void MainWindow::on_gsServerBanList_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openServerBanListDialog();
}

void MainWindow::on_gsSelfPrioritySpeaker_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	toggleSelfPrioritySpeaker();
}

void MainWindow::on_gsRecording_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	recording();
}

void MainWindow::on_gsSelfComment_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openSelfCommentDialog();
}

void MainWindow::on_gsServerTexture_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	changeServerTexture();
}

void MainWindow::on_gsServerTextureRemove_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	removeServerTexture();
}

void MainWindow::on_gsSelfRegister_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	selfRegister();
}

void MainWindow::on_gsAudioStats_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openAudioStatsDialog();
}

void MainWindow::on_gsConfigDialog_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openConfigDialog();
}

void MainWindow::on_gsAudioWizard_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openAudioWizardDialog();
}

void MainWindow::on_gsConfigCert_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openCertWizardDialog();
}

void MainWindow::on_gsAudioTTS_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	enableAudioTTS(!Global::get().s.bTTS);
}

void MainWindow::on_gsHelpAbout_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openAboutDialog();
}

void MainWindow::on_gsHelpAboutQt_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	openAboutQtDialog();
}

void MainWindow::on_gsHelpVersionCheck_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	versionCheck();
}

void MainWindow::on_gsTogglePositionalAudio_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	enablePositionalAudio(!Global::get().s.bPositionalAudio);
}

void MainWindow::on_gsMoveBack_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	on_qaMoveBack_triggered();
}

void MainWindow::on_gsCycleListenerAttenuationMode_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	Global::get().s.alwaysAttenuateListeners = !Global::get().s.alwaysAttenuateListeners;
}

void MainWindow::on_gsListenerAttenuationUp_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	Global::get().s.listenerAttenuationFactor = std::min(Global::get().s.listenerAttenuationFactor + 0.1f, 1.0f);
}

void MainWindow::on_gsListenerAttenuationDown_triggered(bool down, QVariant) {
	if (!down) {
		return;
	}

	Global::get().s.listenerAttenuationFactor = std::max(Global::get().s.listenerAttenuationFactor - 0.1f, 0.0f);
}

void MainWindow::on_gsAdaptivePush_triggered(bool down, QVariant variant) {
	if (Global::get().s.atTransmit == Settings::PushToTalk) {
		on_PushToTalk_triggered(down, std::move(variant));
	} else {
		on_PushToMute_triggered(down, std::move(variant));
	}
}

void MainWindow::whisperReleased(QVariant scdata) {
	if (Global::get().iPushToTalk <= 0)
		return;

	ShortcutTarget st = scdata.value< ShortcutTarget >();

	Global::get().iPushToTalk--;

	removeTarget(&st);
	updateTarget();
}

void MainWindow::onResetAudio() {
	qWarning("MainWindow: Start audio reset");
	Audio::stop();
	Audio::start();
	qWarning("MainWindow: Audio reset complete");
}

void MainWindow::viewCertificate(bool) {
	ViewCert vc(Global::get().sh->qscCert, this);
	vc.exec();
}

/**
 * This function prepares the UI for receiving server data. It gets called once the
 * connection to the server is established but before the server Sync is complete.
 */
void MainWindow::serverConnected() {
	// Connected here rather than at construction because a ServerHandler is created per connection the user
	// opens. An automatic reconnect reuses the same one, though, and connects it again: UniqueConnection is
	// what keeps that from delivering every unit twice (then three times...) - doubling the decode work a
	// viewer does after each network blip.
	if (m_videoGrid && Global::get().sh) {
		connect(Global::get().sh.get(), &ServerHandler::videoUnitReceived, m_videoGrid, &VideoGrid::onVideoUnitReceived,
				static_cast< Qt::ConnectionType >(Qt::QueuedConnection | Qt::UniqueConnection));
	}

	// Connected to the same signal as VideoGrid, in parallel: neither knows about the other, and each
	// only acts on the codecs it cares about.
	if (m_videoStreamDispatcher && Global::get().sh) {
		connect(Global::get().sh.get(), &ServerHandler::videoUnitReceived, m_videoStreamDispatcher,
				&VideoStreamDispatcher::onVideoUnitReceived,
				static_cast< Qt::ConnectionType >(Qt::QueuedConnection | Qt::UniqueConnection));
	}

	// Retransmission requests for our own streams arrive on the network thread; the history they are
	// answered from belongs to this one.
	if (Global::get().sh) {
		connect(Global::get().sh.get(), &ServerHandler::videoNackReceived, this, &MainWindow::onVideoNackReceived,
				static_cast< Qt::ConnectionType >(Qt::QueuedConnection | Qt::UniqueConnection));
	}

	m_reconnectSoundBlocker.reset();

	// No video until this server's first ServerConfig says otherwise - see setServerSpeaksVideo().
	m_serverSpeaksVideo       = false;
	m_serverConfigSeen        = false;
	m_serverMaxVideoBandwidth = 0;

	Global::get().uiSession    = 0;
	Global::get().pPermissions = ChanACL::None;

#ifdef Q_OS_MAC
	// Suppress AppNap while we're connected to a server.
	MUSuppressAppNap(true);
#endif

	Global::get().l->clearIgnore();
	Global::get().l->setIgnore(Log::UserJoin);
	Global::get().l->setIgnore(Log::OtherSelfMute);
	QString host, uname, pw;
	unsigned short port;
	Global::get().sh->getConnectionInfo(host, port, uname, pw);
	Global::get().l->log(Log::ServerConnected, tr("Connected."));
	qaServerDisconnect->setEnabled(true);
	qaServerInformation->setEnabled(true);
	updateFavoriteButton();
	qaServerBanList->setEnabled(true);

	Channel *root = Channel::get(Mumble::ROOT_CHANNEL_ID);
	pmModel->renameChannel(root, tr("Root"));
	pmModel->setCommentHash(root, QByteArray());
	root->uiPermissions = 0;

	qtvUsers->setRowHidden(0, QModelIndex(), false);

	Global::get().bAllowHTML      = true;
	Global::get().uiMessageLength = 5000;
	Global::get().uiImageLength   = 131072;
	Global::get().uiMaxUsers      = 0;

	enableRecording(true);

	if (Global::get().s.bMute || Global::get().s.bDeaf) {
		Global::get().sh->setSelfMuteDeafState(Global::get().s.bMute, Global::get().s.bDeaf);
	}

	// Update QActions and menus
	on_qmServer_aboutToShow();
	on_qmSelf_aboutToShow();
	qmChannel_aboutToShow();
	qmUser_aboutToShow();
	on_qmConfig_aboutToShow();

#ifdef Q_OS_WIN
	TaskList::addToRecentList(Global::get().s.qsLastServer, uname, host, port);
#endif

	// Put the connected server's name in the window title ("Mumble - <name>"). Captured now so it stays
	// correct even if the "last server" setting changes later, and is cleared again on disconnect.
	m_connectedServerName = Global::get().s.qsLastServer;
	updateWindowTitle();

	qdwMinimalViewNote->hide();
}

void MainWindow::serverDisconnected(QAbstractSocket::SocketError err, QString reason) {
	if (m_videoGrid) {
		// Remembered before the grid forgets it, so a viewer is not dropped back to "click to watch" by a
		// blip: see msgVideoState(). Only acted on if the connection comes back within a minute.
		m_resumeWatchAfterReconnect.clear();
		for (const auto &watched : m_videoGrid->watchedStreams()) {
			if (const ClientUser *sender = ClientUser::get(watched.first)) {
				m_resumeWatchAfterReconnect.emplace_back(videoSenderIdentity(sender), watched.second);
			}
		}
		m_resumeWatchDeadlineMsec = QDateTime::currentMSecsSinceEpoch() + 60000;

		// Nobody's video survives the connection that carried it.
		m_videoGrid->clear();
	}

	if (m_videoStreamDispatcher) {
		m_videoStreamDispatcher->clear();
	}

	m_subscribedScreenAudio.clear();
	m_pendingScreenAudioUnsubscribes.clear();

	// Sessions are renumbered on reconnect; viewers report again when they resume watching. Forgotten without
	// a sound: losing the connection is not everyone walking out.
	m_ownStreamViewers.clear();
	m_reportedWatching.clear();
	resetScreenShareViewerSounds();
	refreshOwnViewers();

	// Shares are not stopped here. If this drop is about to be retried (decided at the end of this
	// function), they keep capturing and are re-announced once the new connection is synchronised - see
	// reannounceSharesAfterReconnect() - so a one-second blip does not silently end someone's share, and
	// they do not have to pick their screen again. Otherwise they are stopped at the end.
	m_sharesSurvivingReconnect = (m_videoBroadcaster && m_videoBroadcaster->isActive())
								 || (m_screenVideoBroadcaster && m_screenVideoBroadcaster->isActive());

	// Whatever comes next has to say again whether it has video. Running shares can still be stopped.
	m_serverSpeaksVideo = false;
	m_serverConfigSeen  = false;
	refreshShareActions();

	// The screen-share audio buffers themselves belong to AudioOutput and go with their senders' users.
	m_screenShareVolumes.clear();

	// clear ChannelListener
	Global::get().channelListenerManager->clear();

	// Reset move-back history
	qaMoveBack->setEnabled(false);
	m_previousChannels = {};
	m_movedBackFromChannel.reset();

	Global::get().uiSession        = 0;
	Global::get().pPermissions     = ChanACL::None;
	Global::get().bAttenuateOthers = false;
	qaServerDisconnect->setEnabled(false);
	qaServerAddToFavorites->setEnabled(false);
	qaServerInformation->setEnabled(false);
	qaServerBanList->setEnabled(false);
	qtvUsers->setCurrentIndex(QModelIndex());
	qteChat->setEnabled(false);

	// No server in the window title once disconnected; back to plain "Mumble".
	m_connectedServerName.clear();
	updateWindowTitle();

#ifdef Q_OS_MAC
	// Remove App Nap suppression now that we're disconnected.
	MUSuppressAppNap(false);
#endif

	QString uname, pw, host;
	unsigned short port;
	Global::get().sh->getConnectionInfo(host, port, uname, pw);

	if (Global::get().sh->hasSynchronized()) {
		QList< Shortcut > &shortcuts = Global::get().s.qlShortcuts;
		// Only save server-specific shortcuts if the client and server have been synchronized before as only then
		// did the client actually load them from the DB. If we store them without having loaded them, we will
		// effectively clear the server-specific shortcuts for this server.
		Global::get().db->setShortcuts(Global::get().sh->qbaDigest, shortcuts);

		// Clear server-specific shortcuts from the list of known shortcuts
		auto it = std::remove_if(shortcuts.begin(), shortcuts.end(),
								 [](const Shortcut &shortcut) { return shortcut.isServerSpecific(); });
		if (it != shortcuts.end()) {
			// Some shortcuts have to be removed
			shortcuts.erase(it, shortcuts.end());

			GlobalShortcutEngine::engine->bNeedRemap = true;
		}
	}

	if (aclEdit) {
		aclEdit->reject();
		delete aclEdit;
		aclEdit = nullptr;
	}

	if (banEdit) {
		banEdit->reject();
		delete banEdit;
		banEdit = nullptr;
	}

	if (userEdit) {
		userEdit->reject();
		delete userEdit;
		userEdit = nullptr;
	}

	if (tokenEdit) {
		tokenEdit->reject();
		delete tokenEdit;
		tokenEdit = nullptr;
	}

	QSet< QAction * > qs;
	qs += QSet< QAction * >(qlServerActions.begin(), qlServerActions.end());
	qs += QSet< QAction * >(qlChannelActions.begin(), qlChannelActions.end());
	qs += QSet< QAction * >(qlUserActions.begin(), qlUserActions.end());

	for (QAction *a : qs) {
		delete a;
	}

	qlServerActions.clear();
	qlChannelActions.clear();
	qlUserActions.clear();

	pmModel->removeAll();
	qtvUsers->setRowHidden(0, QModelIndex(), true);

	// Update QActions and menus
	on_qmServer_aboutToShow();
	on_qmSelf_aboutToShow();
	qmChannel_aboutToShow();
	qmUser_aboutToShow();
	on_qmConfig_aboutToShow();

	// We can't record without a server anyway, so we disable the functionality here
	enableRecording(false);

	if (!Global::get().sh->qlErrors.isEmpty()) {
		for (const QSslError &e : Global::get().sh->qlErrors) {
			Global::get().l->log(Log::Warning, tr("SSL Verification failed: %1").arg(e.errorString().toHtmlEscaped()));
		}
		if (!Global::get().sh->qscCert.isEmpty()) {
			QSslCertificate c = Global::get().sh->qscCert.at(0);
			QString basereason;
			QString actual_digest = QString::fromLatin1(c.digest(QCryptographicHash::Sha1).toHex());
			QString digests_section =
				tr("<li>Server certificate digest (SHA-1):\t%1</li>").arg(ViewCert::prettifyDigest(actual_digest));
			QString expected_digest = Global::get().db->getDigest(host, port);
			if (!expected_digest.isNull()) {
				basereason =
					tr("<b>WARNING:</b> The server presented a certificate that was different from the stored one.");
				digests_section.append(tr("<li>Expected certificate digest (SHA-1):\t%1</li>")
										   .arg(ViewCert::prettifyDigest(expected_digest)));
			} else {
				basereason = tr("Server presented a certificate which failed verification.");
			}
			QStringList qsl;
			for (const QSslError &e : Global::get().sh->qlErrors) {
				qsl << QString::fromLatin1("<li>%1</li>").arg(e.errorString().toHtmlEscaped());
			}

			QMessageBox qmb(QMessageBox::Warning, QLatin1String("Mumble"),
							tr("<p>%1</p><ul>%2</ul><p>The specific errors with this certificate are:</p><ol>%3</ol>"
							   "<p>Do you wish to accept this certificate anyway?<br />(It will also be stored so you "
							   "won't be asked this again.)</p>")
								.arg(basereason)
								.arg(digests_section)
								.arg(qsl.join(QString())),
							QMessageBox::Yes | QMessageBox::No, this);

			qmb.setDefaultButton(QMessageBox::No);
			qmb.setEscapeButton(QMessageBox::No);

			QPushButton *qp = qmb.addButton(tr("&View Certificate"), QMessageBox::ActionRole);
			while (true) {
				int res = qmb.exec();

				if (qmb.clickedButton() == qp) {
					ViewCert vc(Global::get().sh->qscCert, this);
					vc.exec();
					continue;
				} else if (res == QMessageBox::Yes) {
					Global::get().db->setDigest(host, port,
												QString::fromLatin1(c.digest(QCryptographicHash::Sha1).toHex()));
					qaServerDisconnect->setEnabled(true);
					on_Reconnect_timeout();
				}
				break;
			}
		}
	} else if (err == QAbstractSocket::SslHandshakeFailedError) {
		QMessageBox msgBox;
		msgBox.addButton(QMessageBox::Ok);
		msgBox.setIcon(QMessageBox::Warning);
		msgBox.setTextFormat(Qt::RichText);
		msgBox.setWindowTitle(tr("SSL error"));
		msgBox.setText(tr("Mumble is unable to establish a secure connection to the server. (\"%1\")").arg(reason));
		// clang-format off
		msgBox.setInformativeText(
			tr("This could be caused by one of the following scenarios:"
			   "<ul>"
			       "<li>Your client and the server use different encryption standards. This could be because you are using "
			       "a very old client or the server you are connecting to is very old. In the first case, you should update "
			       "your client and in the second case you should contact the server administrator so that they can update "
				   "their server.</li>"
				   "<li>Either your client or the server is using an old operating system that doesn't provide up-to-date "
				   "encryption methods. In this case you should consider updating your OS or contacting the server admin "
				   "so that they can update theirs.</li>"
				   "<li>The server you are connecting to isn't actually a Mumble server. Please ensure that the used server "
				   "address really belongs to a Mumble server and not e.g. to a game server.</li>"
				   "<li>The port you are connecting to does not belong to a Mumble server but instead is bound to a "
				   "completely unrelated process on the server-side. Please double-check you have used the correct port.</li>"
				"</ul>"));
		// clang-format on

		msgBox.exec();
	} else {
		if (!reason.isEmpty()) {
			Global::get().l->log(Log::ServerDisconnected,
								 tr("Server connection failed: %1.").arg(reason.toHtmlEscaped()));
		} else {
			Global::get().l->log(Log::ServerDisconnected, tr("Disconnected from server."));
		}

		ConnectDetails details;
		Global::get().sh->getConnectionInfo(details.host, details.port, details.username, details.password);

		switch (rtLast) {
			case MumbleProto::Reject_RejectType_InvalidUsername:
				(new FailedConnectionDialog(std::move(details), ConnectionFailType::InvalidUsername, this))->show();
				break;
			case MumbleProto::Reject_RejectType_UsernameInUse:
				(new FailedConnectionDialog(std::move(details), ConnectionFailType::UsernameAlreadyInUse, this))
					->show();
				break;
			case MumbleProto::Reject_RejectType_WrongUserPW:
				(new FailedConnectionDialog(std::move(details), ConnectionFailType::AuthenticationFailure, this))
					->show();
				break;
			case MumbleProto::Reject_RejectType_WrongServerPW:
				(new FailedConnectionDialog(std::move(details), ConnectionFailType::InvalidServerPassword, this))
					->show();
				break;
			default:
				if (Global::get().s.bReconnect && !reason.isEmpty()) {
					qaServerDisconnect->setEnabled(true);
					if (bRetryServer) {
						qtReconnect->start();
					}
				}
				break;
		}
	}
	AudioInput::setMaxBandwidth(-1);

	if (Global::get().s.bMinimalView) {
		qdwMinimalViewNote->show();
	}

	if (!qtReconnect->isActive()) {
		// Not coming back on its own: a deliberate disconnect, a rejection, or auto-reconnect is off.
		stopAllSharesLocally();
	}

	emit disconnectedFromServer();
}

VideoCongestionController *MainWindow::congestionControllerForStreamId(unsigned int streamID) {
	const auto it = m_videoCongestion.find(streamID);
	return it == m_videoCongestion.end() ? nullptr : &it->second;
}

void MainWindow::onVideoCongestionTick() {
	ServerHandler *sh = Global::get().sh.get();
	if (!sh) {
		return;
	}
	const std::int64_t now  = QDateTime::currentMSecsSinceEpoch();
	const Settings &s       = Global::get().s;
	static const bool ccLog = !qEnvironmentVariableIsEmpty("MUMBLE_VIDEO_STATS");

	// Sender side: for each active outgoing stream, update its controller's ceiling (settings or server
	// cap may have changed) and apply the bitrate it decides. setBitrate is non-destructive, so this costs
	// no keyframe.
	const auto drive = [&](VideoBroadcaster *b, bool screen, unsigned int configuredKbps) {
		if (!b || !b->isActive()) {
			return;
		}
		const unsigned int streamID = b->streamID();
		auto it                     = m_videoCongestion.find(streamID);
		if (it == m_videoCongestion.end()) {
			it = m_videoCongestion.try_emplace(streamID, screen).first;
		}
		it->second.setCeiling(clampToServerVideoBandwidth(configuredKbps));
		const unsigned int target = it->second.tick(now);
		b->setBitrate(target);
		if (ccLog) {
			qInfo("VideoCC tx stream=%u ceiling=%u floor=%u target=%u", streamID,
				  clampToServerVideoBandwidth(configuredKbps), it->second.floor(), target);
		}
	};
	drive(m_videoBroadcaster, false, static_cast< unsigned int >(s.iVideoBitrate));
	if (m_screenVideoBroadcaster) {
		drive(m_screenVideoBroadcaster, true, screenShareBitrate(s, m_screenVideoBroadcaster->codec()));
	}

	// Forget controllers whose stream is no longer being sent.
	for (auto it = m_videoCongestion.begin(); it != m_videoCongestion.end();) {
		const bool live =
			(m_videoBroadcaster && m_videoBroadcaster->isActive() && m_videoBroadcaster->streamID() == it->first)
			|| (m_screenVideoBroadcaster && m_screenVideoBroadcaster->isActive()
				&& m_screenVideoBroadcaster->streamID() == it->first);
		it = live ? std::next(it) : m_videoCongestion.erase(it);
	}

	// Receiver side: report this client's reception loss for each stream it is watching, as a delta over the
	// last second, so the sender's controller can react.
	if (!m_videoGrid) {
		return;
	}
	std::set< std::uint64_t > watchedKeys;
	for (const auto &key : m_videoGrid->watchedStreamKeys()) {
		const unsigned int sender   = key.first;
		const unsigned int streamID = key.second;
		const std::uint64_t mapKey  = (static_cast< std::uint64_t >(sender) << 32) | streamID;
		watchedKeys.insert(mapKey);

		Mumble::Protocol::VideoReassembler::StreamLoss loss;
		sh->videoStreamLoss(sender, streamID, loss);

		const auto prevIt = m_videoLossSnapshot.find(mapKey);
		if (prevIt == m_videoLossSnapshot.end()) {
			// First look at this stream: record a baseline and skip. A delta needs two samples, and this
			// also sidesteps the keyframe-join loss spike a freshly watched stream reports.
			m_videoLossSnapshot[mapKey] = { loss.completed, loss.expired };
			continue;
		}

		const std::uint64_t dComp = loss.completed - prevIt->second.first;
		const std::uint64_t dExp  = loss.expired - prevIt->second.second;
		prevIt->second            = { loss.completed, loss.expired };

		const std::uint64_t denom   = dComp + dExp;
		const unsigned int permille = denom == 0 ? 0u : static_cast< unsigned int >((1000 * dExp) / denom);

		MumbleProto::VideoSubscribe fb;
		fb.set_session(sender);
		fb.set_stream_id(streamID);
		fb.set_subscribe(true);   // a feedback report must not read as an unsubscribe (subscribe defaults false)
		fb.set_observed_loss_permille(permille);
		fb.set_last_complete_frame(loss.maxCompleteFrame);
		sh->sendMessage(fb);
		if (ccLog) {
			qInfo("VideoCC rx-report sender=%u stream=%u permille=%u dExp=%llu dComp=%llu", sender, streamID,
				  permille, static_cast< unsigned long long >(dExp), static_cast< unsigned long long >(dComp));
		}
	}

	// Forget snapshots for streams no longer watched.
	for (auto it = m_videoLossSnapshot.begin(); it != m_videoLossSnapshot.end();) {
		it = watchedKeys.count(it->first) ? std::next(it) : m_videoLossSnapshot.erase(it);
	}
}

void MainWindow::onVideoNackReceived(const QByteArray &serializedNack) {
	MumbleUDP::VideoNack nack;
	if (!Global::get().sh
		|| !nack.ParseFromArray(serializedNack.constData(), static_cast< int >(serializedNack.size()))) {
		return;
	}

	if (nack.sender_session() == Global::get().uiSession) {
		Global::get().sh->resendVideoUnits(nack);

		// A NACK for one of our streams is a congestion signal: feed it to that stream's controller.
		if (VideoCongestionController *cc = congestionControllerForStreamId(nack.stream_id())) {
			cc->onNack(nack.requester_session(), QDateTime::currentMSecsSinceEpoch());
		}
	}
}

QString MainWindow::videoSenderIdentity(const ClientUser *user) {
	// The certificate hash survives a reconnect and cannot be claimed by someone else; the name is the
	// fallback for a user without a certificate.
	return user->qsHash.isEmpty() ? QLatin1String("name:") + user->qsName : user->qsHash;
}

void MainWindow::stopAllSharesLocally() {
	m_sharesSurvivingReconnect = false;

	if (m_videoBroadcaster) {
		m_videoBroadcaster->stop();
	}

	if (m_screenVideoBroadcaster) {
		m_screenVideoBroadcaster->stop();
	}

	if (m_screenAudioBroadcaster) {
		m_screenAudioBroadcaster->stop();
	}
}

void MainWindow::keepSurvivingSharesOnlyFor(const QString &host, unsigned short port, const QString &user) {
	if (!m_sharesSurvivingReconnect) {
		return;
	}

	QString droppedHost, droppedUser, droppedPassword;
	unsigned short droppedPort = 0;

	if (Global::get().sh) {
		Global::get().sh->getConnectionInfo(droppedHost, droppedPort, droppedUser, droppedPassword);
	}

	// Host names compare without case, as DNS does. The same server under another name (its IP address, an
	// alias) counts as a different one: a stopped share costs a click to start again, a share announced
	// where the user did not mean to share costs their privacy.
	if (host.compare(droppedHost, Qt::CaseInsensitive) == 0 && port == droppedPort && user == droppedUser) {
		return;
	}

	Global::get().l->log(Log::Warning, tr("Your camera and screen shares were stopped. They were waiting to resume on "
										  "%1, not on the server you are connecting to now.")
										   .arg(Log::msgColor(droppedHost.toHtmlEscaped(), Log::Server)));
	stopAllSharesLocally();
}

void MainWindow::setServerSpeaksVideo(bool speaks) {
	m_serverSpeaksVideo = speaks;

	if (Global::get().sh) {
		Global::get().sh->setMediaFraming(speaks ? ServerHandler::MediaFraming::ChannelByte
												 : ServerHandler::MediaFraming::Plain);
		// The ping msgServerSync() sent went nowhere while the framing was undecided. This one is what
		// brings UDP up.
		Global::get().sh->sendPing();
	}

	if (speaks) {
		// Shares kept alive across an automatic reconnect - see serverDisconnected().
		reannounceSharesAfterReconnect();
	} else if (m_sharesSurvivingReconnect) {
		// Reconnected, but to a server that has no video: there is nothing to announce them to.
		Global::get().l->log(Log::Warning, tr("This server does not support video, so your shares were stopped."));
		stopAllSharesLocally();
	} else {
		// Said out loud, once per connection. Both share buttons are about to be greyed out by
		// refreshShareActions(), and until now that was the entire explanation a user got for why the
		// feature they installed this client for is missing. It is the first thing that happens to anyone
		// who joins a friend's existing Mumble server, and the README's caveat about needing both halves
		// is in the README, not in front of them.
		Global::get().l->log(Log::Information,
							 tr("This server does not have video support, so camera and screen sharing are "
								"unavailable here. Both the client and the server have to be Mumble Video."));
	}

	refreshShareActions();
}

void MainWindow::refreshShareActions() {
	// The tooltip carries the reason too, because a greyed-out button is what a user comes back to
	// later, long after the log line has scrolled away.
	const QString unavailable = tr("This server does not have video support.");

	if (m_shareCameraAction) {
		m_shareCameraAction->setEnabled(m_serverSpeaksVideo || m_shareCameraAction->isChecked());
		m_shareCameraAction->setToolTip(m_serverSpeaksVideo ? QString() : unavailable);
	}

	if (m_shareScreenAction) {
		m_shareScreenAction->setEnabled(m_serverSpeaksVideo || m_shareScreenAction->isChecked());
		m_shareScreenAction->setToolTip(m_serverSpeaksVideo ? QString() : unavailable);
	}
}

unsigned int MainWindow::clampToServerVideoBandwidth(unsigned int kbps) const {
	if (m_serverMaxVideoBandwidth == 0) {
		return kbps;
	}

	return std::min(kbps, std::max(1u, m_serverMaxVideoBandwidth / 1000));
}

void MainWindow::reannounceSharesAfterReconnect() {
	if (!m_sharesSurvivingReconnect) {
		return;
	}
	m_sharesSurvivingReconnect = false;

	if (!Global::get().sh || !Global::get().sh->isRunning()) {
		return;
	}

	bool resumed = false;

	if (m_videoBroadcaster && m_videoBroadcaster->isActive()) {
		const Settings &settings = Global::get().s;

		MumbleProto::VideoState camera;
		camera.set_stream_id(m_videoBroadcaster->streamID());
		camera.set_active(true);
		camera.set_codec(announcedCodec(m_videoBroadcaster->codec()));
		camera.set_width(static_cast< unsigned int >(settings.iVideoWidth));
		camera.set_height(static_cast< unsigned int >(settings.iVideoHeight));
		camera.set_max_framerate(static_cast< unsigned int >(settings.iVideoFramerate));
		camera.set_source_kind(MumbleProto::VideoState_SourceKind_Camera);
		setPrivacySafeSourceName(camera);
		Global::get().sh->sendMessage(camera);

		m_videoBroadcaster->requestKeyframe();
		resumed = true;
	}

	// A Linux portal share that never delivered its first frame was never announced, and will be when that
	// frame arrives.
	if (m_screenVideoBroadcaster && m_screenVideoBroadcaster->isActive() && !m_screenAwaitingFrame) {
		const auto sourceKind = static_cast< MumbleProto::VideoState_SourceKind >(m_screenSourceKind);

		// Audio first, for the reason given in toggleScreenShare().
		if (m_screenAudioBroadcaster && m_screenAudioBroadcaster->isActive()) {
			MumbleProto::VideoState audio;
			audio.set_stream_id(m_screenAudioBroadcaster->streamID());
			audio.set_active(true);
			audio.set_codec(MumbleProto::VideoState_Codec_OpusAudio);
			audio.set_source_kind(sourceKind);
			setPrivacySafeSourceName(audio);
			Global::get().sh->sendMessage(audio);
		}

		MumbleProto::VideoState screen;
		screen.set_stream_id(m_screenVideoBroadcaster->streamID());
		screen.set_active(true);
		screen.set_codec(announcedCodec(m_screenVideoBroadcaster->codec()));
		screen.set_source_kind(sourceKind);
		setPrivacySafeSourceName(screen);
		const QSize size = m_screenVideoBroadcaster->frameSize();
		if (!size.isEmpty()) {
			screen.set_width(static_cast< unsigned int >(size.width()));
			screen.set_height(static_cast< unsigned int >(size.height()));
		}
		Global::get().sh->sendMessage(screen);

		m_screenVideoBroadcaster->requestKeyframe();
		resumed = true;
	}

	if (resumed) {
		Global::get().l->log(Log::Information, tr("Reconnected: your shares are live again."));
	}
}

void MainWindow::resolverError(QAbstractSocket::SocketError, QString reason) {
	if (!reason.isEmpty()) {
		Global::get().l->log(Log::ServerDisconnected, tr("Server connection failed: %1.").arg(reason.toHtmlEscaped()));
	} else {
		Global::get().l->log(Log::ServerDisconnected, tr("Server connection failed."));
	}

	if (Global::get().s.bReconnect) {
		qaServerDisconnect->setEnabled(true);
		if (bRetryServer) {
			qtReconnect->start();
		}
	}
}

void MainWindow::showRaiseWindow() {
	setWindowState(windowState() & ~Qt::WindowMinimized);
	QTimer::singleShot(0, [this]() {
		show();
		raise();
		activateWindow();
		setWindowState(windowState() | Qt::WindowActive);
	});
}

void MainWindow::highlightWindow() {
	QApplication::alert(this);
}

void MainWindow::on_qaTalkingUIToggle_triggered() {
	if (!Global::get().talkingUI) {
		qCritical("MainWindow: Attempting to show Talking UI before it has been created!");
		return;
	}

	Global::get().talkingUI->setVisible(!Global::get().talkingUI->isVisible());

	Global::get().s.bShowTalkingUI = Global::get().talkingUI->isVisible();
}

/**
 * This function updates the qteChat bar default text according to
 * the selected user/channel in the users treeview.
 */
void MainWindow::qtvUserCurrentChanged(const QModelIndex &, const QModelIndex &) {
	updateChatBar();
}

void MainWindow::updateChatBar() {
	User *p    = pmModel->getUser(qtvUsers->currentIndex());
	Channel *c = pmModel->getChannel(qtvUsers->currentIndex());

	if (Global::get().uiSession == 0) {
		qteChat->setDefaultText(tr("<center>Not connected</center>"), true);
	} else if (!Global::get().s.bChatBarUseSelection || !p || p->uiSession == Global::get().uiSession) {
		// Channel tree target
		if (!Global::get().s.bChatBarUseSelection || !c) // If no channel selected fallback to current one
			c = ClientUser::get(Global::get().uiSession)->cChannel;

		qteChat->setDefaultText(
			tr("<center>Type message to channel '%1' here</center>").arg(c->qsName.toHtmlEscaped()));
	} else {
		// User target
		qteChat->setDefaultText(tr("<center>Type message to user '%1' here</center>").arg(p->qsName.toHtmlEscaped()));
	}

	updateMenuPermissions();
}

void MainWindow::customEvent(QEvent *evt) {
	if (evt->type() == MB_QEVENT) {
		MessageBoxEvent *mbe = static_cast< MessageBoxEvent * >(evt);
		Global::get().l->log(Log::Information, mbe->msg);
		return;
	} else if (evt->type() == OU_QEVENT) {
		OpenURLEvent *oue = static_cast< OpenURLEvent * >(evt);
		openUrl(oue->url);
		return;
	} else if (evt->type() != SERVERSEND_EVENT) {
		return;
	}

	ServerHandlerMessageEvent *shme = static_cast< ServerHandlerMessageEvent * >(evt);

#ifdef QT_NO_DEBUG
#	define PROCESS_MUMBLE_TCP_MESSAGE(name, value)                                                    \
		case Mumble::Protocol::TCPMessageType::name: {                                                 \
			MumbleProto::name msg;                                                                     \
			if (msg.ParseFromArray(shme->qbaMsg.constData(), static_cast< int >(shme->qbaMsg.size()))) \
				msg##name(msg);                                                                        \
			break;                                                                                     \
		}
#else
#	define PROCESS_MUMBLE_TCP_MESSAGE(name, value)                                                      \
		case Mumble::Protocol::TCPMessageType::name: {                                                   \
			MumbleProto::name msg;                                                                       \
			if (msg.ParseFromArray(shme->qbaMsg.constData(), static_cast< int >(shme->qbaMsg.size()))) { \
				printf("%s:\n", #name);                                                                  \
				msg.PrintDebugString();                                                                  \
				msg##name(msg);                                                                          \
			}                                                                                            \
			break;                                                                                       \
		}
#endif
	switch (shme->type) { MUMBLE_ALL_TCP_MESSAGES }


#undef PROCESS_MUMBLE_TCP_MESSAGE
}


void MainWindow::on_qteLog_anchorClicked(const QUrl &url) {
	if (!handleSpecialContextMenu(url, QCursor::pos(), true)) {
#if defined(Q_OS_MAC) && defined(USE_OVERLAY)
		// Clicking a link can cause the user's default browser to pop up while
		// we're intercepting all events. This can be very confusing (because
		// the user can't click on anything before they dismiss the overlay
		// by hitting their toggle hotkey), so let's disallow clicking links
		// when embedded into the overlay for now.
		if (Global::get().ocIntercept)
			return;
#endif
		if (url.scheme() != QLatin1String("file") && url.scheme() != QLatin1String("qrc") && !url.isRelative())
			QDesktopServices::openUrl(url);
	}
}

void MainWindow::on_qteLog_highlighted(const QUrl &url) {
	if (url.scheme() == QString::fromLatin1("clientid") || url.scheme() == QString::fromLatin1("channelid"))
		return;

	if (!url.isValid())
		QToolTip::hideText();
	else {
		if (isActiveWindow()) {
			QToolTip::showText(QCursor::pos(), url.toString(), qteLog, QRect());
		}
	}
}

void MainWindow::context_triggered() {
	QAction *a = qobject_cast< QAction * >(sender());

	Channel *c    = pmModel->getChannel(qtvUsers->currentIndex());
	ClientUser *p = pmModel->getUser(qtvUsers->currentIndex());

	MumbleProto::ContextAction mpca;
	mpca.set_action(u8(a->data().toString()));
	if (p && p->uiSession)
		mpca.set_session(p->uiSession);
	if (c)
		mpca.set_channel_id(c->iId);
	Global::get().sh->sendMessage(mpca);
}

/**
 * Presents a file open dialog, opens the selected picture and returns it.
 * @return Pair consisting of the raw file contents and the image. Uninitialized on error or cancel.
 */
QPair< QByteArray, QImage > MainWindow::openImageFile() {
	QPair< QByteArray, QImage > retval;

	QString fname =
		QFileDialog::getOpenFileName(this, tr("Choose image file"), getImagePath(), tr("Images (*.png *.jpg *.jpeg)"));

	if (fname.isNull())
		return retval;

	QFile f(fname);
	if (!f.open(QIODevice::ReadOnly)) {
		QMessageBox::warning(this, tr("Failed to load image"), tr("Could not open file for reading."));
		return retval;
	}

	updateImagePath(fname);

	QByteArray qba = f.readAll();
	f.close();

	QBuffer qb(&qba);
	qb.open(QIODevice::ReadOnly);

	QImageReader qir;
	qir.setAutoDetectImageFormat(false);

	QByteArray fmt;
	if (!RichTextImage::isValidImage(qba, fmt)) {
		QMessageBox::warning(this, tr("Failed to load image"), tr("Image format not recognized."));
		return retval;
	}

	qir.setFormat(fmt);
	qir.setDevice(&qb);

	QImage img = qir.read();
	if (img.isNull()) {
		QMessageBox::warning(this, tr("Failed to load image"), tr("Image format not recognized."));
		return retval;
	}

	retval.first  = qba;
	retval.second = img;

	return retval;
}

void MainWindow::logChangeNotPermanent(const QString &actionName, ClientUser *const p) const {
	Global::get().l->log(
		Log::Warning,
		QObject::tr(
			"\"%1\" could not be saved permanently and is lost on restart because %2 does not have a certificate.")
			.arg(actionName)
			.arg(Log::formatClientUser(p, Log::Target)));
}

void MainWindow::destroyUserInformation() {
	UserInformation *ui = static_cast< UserInformation * >(sender());
	QMap< unsigned int, UserInformation * >::iterator i;
	for (i = qmUserInformations.begin(); i != qmUserInformations.end(); ++i) {
		if (i.value() == ui) {
			qmUserInformations.erase(i);
			return;
		}
	}
}

void MainWindow::openServerConnectDialog(bool autoconnect) {
	// Wait for this window to be mapped before opening the dialog, otherwise
	// Wayland compositors may not recognize the parent-child relationship.
	if (!windowHandle() || !windowHandle()->isExposed()) {
		// Ensure windowHandle() is non-null by forcing native window creation
		setAttribute(Qt::WA_NativeWindow);
		windowHandle()->installEventFilter(
			new ExposeEventFilter(this, [this, autoconnect]() { openServerConnectDialog(autoconnect); }));
		return;
	}

	ConnectDialog *cd = new ConnectDialog(this, autoconnect);
	int res           = cd->exec();

	if (cd->qsServer.isEmpty() || (cd->usPort == 0) || cd->qsUsername.isEmpty())
		res = QDialog::Rejected;

	if (res == QDialog::Accepted) {
		keepSurvivingSharesOnlyFor(cd->qsServer, cd->usPort, cd->qsUsername);
		recreateServerHandler();
		qsDesiredChannel = QString();
		rtLast           = MumbleProto::Reject_RejectType_None;
		bRetryServer     = true;
		qaServerDisconnect->setEnabled(true);
		Global::get().l->log(
			Log::Information,
			tr("Connecting to server %1.").arg(Log::msgColor(cd->qsServer.toHtmlEscaped(), Log::Server)));
		Global::get().sh->setConnectionInfo(cd->qsServer, cd->usPort, cd->qsUsername, cd->qsPassword);
		Global::get().sh->start(QThread::TimeCriticalPriority);
	}
	delete cd;

	// update because the user might have changed his favorites
	updateFavoriteButton();
}

void MainWindow::disconnectFromServer() {
	if (qtReconnect->isActive()) {
		qtReconnect->stop();
		qaServerDisconnect->setEnabled(false);
	}

	m_reconnectSoundBlocker.reset();

	if (Global::get().sh && Global::get().sh->isRunning()) {
		Global::get().sh->disconnect();
	} else {
		// Already disconnected and waiting to reconnect: shares were being kept alive for that, and the user
		// has just called it off. (A live connection stops them in serverDisconnected().)
		stopAllSharesLocally();
	}
}

void MainWindow::addServerAsFavorite() {
	if (Global::get().uiSession == 0) {
		return;
	}
	QString host, username, password;
	unsigned short port;
	Global::get().sh->getConnectionInfo(host, port, username, password);
	ServerItem currentServer = ServerItem(host, host, port, username, password);
	Global::get().db->addFavorite(currentServer.toFavoriteServer());
	qaServerAddToFavorites->setEnabled(false);
	Global::get().l->log(Log::Information,
						 tr("Added %1 to favorites.").arg(Log::msgColor(host.toHtmlEscaped(), Log::Server)));
}

void MainWindow::openServerInformationDialog() {
	ServerInformation *infoDialog = new ServerInformation(this);
	infoDialog->show();
}

void MainWindow::openServerTokensDialog() {
	if (tokenEdit) {
		tokenEdit->reject();
		delete tokenEdit;
		tokenEdit = nullptr;
	}

	tokenEdit = new Tokens(this);
	tokenEdit->show();
}

void MainWindow::openServerUserListDialog() {
	Global::get().sh->requestUserList();

	if (userEdit) {
		userEdit->reject();
		delete userEdit;
		userEdit = nullptr;
	}
}

void MainWindow::openServerBanListDialog() {
	Global::get().sh->requestBanList();

	if (banEdit) {
		banEdit->reject();
		delete banEdit;
		banEdit = nullptr;
	}
}

void MainWindow::toggleSelfPrioritySpeaker() {
	ClientUser *p = ClientUser::get(Global::get().uiSession);
	if (!p)
		return;

	MumbleProto::UserState mpus;
	mpus.set_session(p->uiSession);
	mpus.set_priority_speaker(!p->bPrioritySpeaker);
	Global::get().sh->sendMessage(mpus);
}

void MainWindow::recording() {
	if (voiceRecorderDialog) {
		voiceRecorderDialog->show();
		voiceRecorderDialog->raise();
		voiceRecorderDialog->activateWindow();
	} else {
		voiceRecorderDialog = new VoiceRecorderDialog(this);
		connect(voiceRecorderDialog, SIGNAL(finished(int)), this, SLOT(voiceRecorderDialog_finished(int)));
		QObject::connect(Global::get().sh.get(), &ServerHandler::disconnected, voiceRecorderDialog, &QDialog::reject);
		voiceRecorderDialog->show();
	}
}

void MainWindow::openSelfCommentDialog() {
	ClientUser *p = ClientUser::get(Global::get().uiSession);
	if (!p)
		return;

	if (!p->qbaCommentHash.isEmpty() && p->qsComment.isEmpty()) {
		p->qsComment = QString::fromUtf8(Global::get().db->blob(p->qbaCommentHash));
		if (p->qsComment.isEmpty()) {
			pmModel->uiSessionComment = ~(p->uiSession);
			MumbleProto::RequestBlob mprb;
			mprb.add_session_comment(p->uiSession);
			Global::get().sh->sendMessage(mprb);
			return;
		}
	}

	unsigned int session = p->uiSession;

	::TextMessage *texm = new ::TextMessage(this, tr("Change your comment"));

	texm->rteMessage->setText(p->qsComment);
	int res = texm->exec();

	p = ClientUser::get(session);

	if (p && (res == QDialog::Accepted)) {
		const QString &msg = texm->message();
		MumbleProto::UserState mpus;
		mpus.set_session(session);
		mpus.set_comment(u8(msg));
		Global::get().sh->sendMessage(mpus);

		if (!msg.isEmpty())
			Global::get().db->setBlob(sha1(msg), msg.toUtf8());
	}
	delete texm;
}

void MainWindow::changeServerTexture() {
	QPair< QByteArray, QImage > choice = openImageFile();
	if (choice.first.isEmpty())
		return;

	const QImage &img = choice.second;

	if ((img.height() <= 1024) && (img.width() <= 1024))
		Global::get().sh->setUserTexture(Global::get().uiSession, choice.first);
}

void MainWindow::removeServerTexture() {
	Global::get().sh->setUserTexture(Global::get().uiSession, QByteArray());
}

void MainWindow::selfRegister() {
	ClientUser *p = ClientUser::get(Global::get().uiSession);
	if (!p)
		return;

	QMessageBox::StandardButton result;
	result =
		QMessageBox::question(this, tr("Register yourself as %1").arg(p->qsName),
							  tr("<p>You are about to register yourself on this server. This action cannot be undone, "
								 "and your username cannot be changed once this is done. You will forever be known as "
								 "'%1' on this server.</p><p>Are you sure you want to register yourself?</p>")
								  .arg(p->qsName.toHtmlEscaped()),
							  QMessageBox::Yes | QMessageBox::No);

	if (result == QMessageBox::Yes)
		Global::get().sh->registerUser(p->uiSession);
}

void MainWindow::openAudioStatsDialog() {
	AudioStats *as = new AudioStats(this);
	as->show();
}

void MainWindow::openConfigDialog() {
	ConfigDialog *dlg = new ConfigDialog(this);

	Global::get().inConfigUI = true;

	QObject::connect(dlg, &ConfigDialog::settingsAccepted, Global::get().talkingUI, &TalkingUI::on_settingsChanged);
	QObject::connect(dlg, &ConfigDialog::settingsAccepted, []() {
		if (Global::get().s.requireThemeApplication) {
			Themes::apply();
		}
	});
	// On Apply as well as OK, so a camera chosen while sharing shows up while the dialog is still open.
	QObject::connect(dlg, &ConfigDialog::settingsAccepted, this, &MainWindow::applyCameraSettings);

	if (dlg->exec() == QDialog::Accepted) {
		setupView(false);
		showRaiseWindow();
		updateTransmitModeComboBox(Global::get().s.atTransmit);
		updateUserModel();
		emit talkingStatusChanged();

		if (Global::get().s.requireRestartToApply) {
			if (Global::get().s.requireRestartToApply
				&& QMessageBox::question(
					   this, tr("Restart Mumble?"),
					   tr("Some settings will only apply after a restart of Mumble. Restart Mumble now?"),
					   QMessageBox::Yes | QMessageBox::No)
					   == QMessageBox::Yes) {
				forceQuit     = true;
				restartOnQuit = true;

				close();
			}
		}
	}

	Global::get().inConfigUI = false;

	delete dlg;
}

void MainWindow::openVideoWizardDialog() {
	VideoWizard wizard(this);

	// Marked as seen either way: somebody who cancels has decided against video, and re-prompting them
	// on every launch would be the wrong reading of that.
	if (wizard.exec() == QDialog::Accepted) {
		wizard.applyTo(Global::get().s);
		applyCameraSettings();
	}

	Global::get().s.videoWizardShown = true;
}

void MainWindow::openAudioWizardDialog() {
	AudioWizard *aw = new AudioWizard(this);
	aw->exec();
	delete aw;
}

void MainWindow::openCertWizardDialog() {
	CertWizard *cw = new CertWizard(this);
	cw->exec();
	delete cw;
}

void MainWindow::enableAudioTTS(bool enable) {
	Global::get().s.bTTS = enable;
}

void MainWindow::openAboutDialog() {
	AboutDialog adAbout(this);
	adAbout.exec();
}

void MainWindow::openAboutQtDialog() {
	QMessageBox::aboutQt(this, tr("About Qt"));
}

void MainWindow::versionCheck() {
#ifndef NO_UPDATE_CHECK
	new VersionCheck(false, this);
#endif
}

void MainWindow::enablePositionalAudio(bool enable) {
	Global::get().s.bPositionalAudio = enable;
}

void MainWindow::on_muteCuePopup_triggered() {
	if (Global::get().s.muteCueShown || Global::get().inConfigUI) {
		return;
	}

	Global::get().s.muteCueShown = true;
	QMessageBox mb(
		QMessageBox::Warning, QLatin1String("Mumble"),
		tr("That sound was the mute cue. It activates when you speak while muted. Would you like to keep it enabled?"),
		QMessageBox::NoButton, this);
	QPushButton *accept = mb.addButton(tr("Yes"), QMessageBox::YesRole);
	QPushButton *reject = mb.addButton(tr("No"), QMessageBox::NoRole);
	mb.setDefaultButton(accept);
	mb.setEscapeButton(accept);
	mb.exec();

	if (mb.clickedButton() == reject) {
		Global::get().s.bTxMuteCue = false;
	}
}

void MainWindow::showImageDialog() {
	if (!qtcSaveImageCursor.isNull() && qtcSaveImageCursor.charFormat().isImageFormat()) {
		QTextImageFormat imgFmt = qtcSaveImageCursor.charFormat().toImageFormat();
		QString resName         = imgFmt.name();
		QVariant res            = qteLog->document()->resource(QTextDocument::ImageResource, resName);
		QImage img              = res.value< QImage >();

		if (!img.isNull()) {
			QPixmap pixmap             = QPixmap::fromImage(img);
			ResponsiveImageDialog *dlg = new ResponsiveImageDialog(pixmap, this);
			dlg->exec();
			delete dlg;
		} else {
			QMessageBox::warning(this, tr("Error"), tr("Failed to decode image."));
		}
	}
}
