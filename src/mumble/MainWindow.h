// Copyright The Mumble Developers. All rights reserved.
// Use of this source code is governed by a BSD-style license
// that can be found in the LICENSE file at the root of the
// Mumble source tree or at <https://www.mumble.info/LICENSE>.

#ifndef MUMBLE_MUMBLE_MAINWINDOW_H_
#define MUMBLE_MUMBLE_MAINWINDOW_H_

#include <QtCore/QPointer>
#include <QtCore/QtGlobal>
#include <QtNetwork/QAbstractSocket>
#include <QtWidgets/QMainWindow>
#include <QtWidgets/QSizeGrip>

#include "AudioOutputToken.h"
#include "CustomElements.h"
#include "Log.h"
#include "VideoCongestionController.h"
#include "MUComboBox.h"
#include "Mumble.pb.h"
#include "MumbleProtocol.h"
#include "QtUtils.h"
#include "Usage.h"
#include "UserLocalNicknameDialog.h"

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <stack>
#include <unordered_map>

#include "ui_MainWindow.h"

#define MB_QEVENT (QEvent::User + 939)
#define OU_QEVENT (QEvent::User + 940)

class ACLEditor;
class BanEditor;
class UserEdit;
class ServerHandler;
class GlobalShortcut;
class TextToSpeech;
class UserModel;
class Tokens;
class Channel;
class UserInformation;
class VoiceRecorderDialog;
class PositionalAudioViewer;
class PTTButtonWidget;

namespace Search {
class SearchDialog;
}

class MenuLabel;
class ListenerVolumeSlider;
class UserLocalVolumeSlider;

struct ShortcutTarget;

struct ContextMenuTarget {
	ClientUser *user = nullptr;
	Channel *channel = nullptr;
};

class MessageBoxEvent : public QEvent {
public:
	QString msg;
	MessageBoxEvent(QString msg);
};

class OpenURLEvent : public QEvent {
public:
	QUrl url;
	OpenURLEvent(QUrl url);
};


class ScreenAudioBroadcaster;
class ScreenAwake;
class VideoBroadcaster;
class VideoGrid;
class VideoStreamDispatcher;

class MainWindow : public QMainWindow, public Ui::MainWindow {
	friend class UserModel;

private:
	Q_OBJECT
	Q_DISABLE_COPY(MainWindow)
public:
	UserModel *pmModel;
	QMenu *qmUser;
	QMenu *qmChannel;
	QMenu *qmListener;
	QMenu *qmDeveloper;
	QIcon qiIcon, qiIconMutePushToMute, qiIconMuteSelf, qiIconMuteServer, qiIconDeafSelf, qiIconDeafServer,
		qiIconMuteSuppressed;
	QIcon qiTalkingOn, qiTalkingWhisper, qiTalkingShout, qiTalkingOff;
	QIcon m_iconInformation;
	std::unordered_map< unsigned int, qt_unique_ptr< UserLocalNicknameDialog > > qmUserNicknameTracker;

	/// "Action" for when there are no actions available
	QAction *qaEmpty;

	GlobalShortcut *gsPushTalk, *gsResetAudio, *gsMuteSelf, *gsDeafSelf;
	GlobalShortcut *gsUnlink, *gsPushMute, *gsJoinChannel;
#ifdef USE_OVERLAY
	GlobalShortcut *gsToggleOverlay;
#endif
	GlobalShortcut *gsMinimal, *gsVolumeUp, *gsVolumeDown, *gsWhisper, *gsLinkChannel, *gsListenChannel;
	GlobalShortcut *gsCycleTransmitMode, *gsToggleMainWindowVisibility, *gsTransmitModePushToTalk,
		*gsTransmitModeContinuous, *gsTransmitModeVAD;
	GlobalShortcut *gsSendTextMessage, *gsSendClipboardTextMessage;
	GlobalShortcut *gsToggleTalkingUI;
	GlobalShortcut *gsToggleSearch;
	GlobalShortcut *gsServerConnect, *gsServerDisconnect, *gsServerInformation, *gsServerTokens;
	GlobalShortcut *gsServerUserList, *gsServerBanList;
	GlobalShortcut *gsSelfPrioritySpeaker;
	GlobalShortcut *gsRecording;
	GlobalShortcut *gsSelfComment, *gsServerTexture, *gsServerTextureRemove;
	GlobalShortcut *gsSelfRegister, *gsAudioStats;
	GlobalShortcut *gsConfigDialog, *gsAudioWizard, *gsConfigCert;
	GlobalShortcut *gsAudioTTS;
	GlobalShortcut *gsHelpAbout, *gsHelpAboutQt, *gsHelpVersionCheck;
	GlobalShortcut *gsTogglePositionalAudio;
	GlobalShortcut *gsMoveBack;
	GlobalShortcut *gsCycleListenerAttenuationMode, *gsListenerAttenuationUp, *gsListenerAttenuationDown;
	GlobalShortcut *gsAdaptivePush;

	DockTitleBar *dtbLogDockTitle, *dtbChatDockTitle;

	ACLEditor *aclEdit;
	BanEditor *banEdit;
	UserEdit *userEdit;
	Tokens *tokenEdit;

	VoiceRecorderDialog *voiceRecorderDialog;

	MumbleProto::Reject_RejectType rtLast;
	bool bRetryServer;
	QString qsDesiredChannel;

	bool forceQuit;
	/// Restart the client after shutdown
	bool restartOnQuit;

	/// Contains the cursor whose position is immediately before the image to
	/// save when activating the "Save Image As..." context menu item.
	QTextCursor qtcSaveImageCursor;

	QPointer< Channel > cContextChannel;
	QPointer< ClientUser > cuContextUser;

	QPoint qpContextPosition;

	void recheckTTS();
	void msgBox(QString msg);
	void setOnTop(bool top);
	void setShowDockTitleBars(bool doShow);
	void updateAudioToolTips();
	void updateUserModel();
	void focusNextMainWidget();
	QPair< QByteArray, QImage > openImageFile();

	/// Restores the saved window geometry and dock/toolbar layout. Returns whether a saved layout was actually
	/// restored. With holdLatchUntilShown, the crash latch it sets (Settings::preventWindowStates) stays set
	/// until the window has been shown and laid out, rather than being cleared as soon as Qt returns: see
	/// releaseWindowStateLatch().
	bool loadState(bool minimalView, bool holdLatchUntilShown = false);
	void storeState(bool minimalView);

	void updateChatBar();
	void openTextMessageDialog(ClientUser *p);
	void openUserLocalNicknameDialog(const ClientUser &p);

#ifdef Q_OS_WIN
	bool nativeEvent(const QByteArray &eventType, void *message, qintptr *result) Q_DECL_OVERRIDE;
	unsigned int uiNewHardware;
#endif
protected:
	Usage uUsage;
	QTimer *qtReconnect;
	std::unique_ptr< NotificationSoundBlocker > m_reconnectSoundBlocker;

	QList< QAction * > qlServerActions;
	QList< QAction * > qlChannelActions;
	QList< QAction * > qlUserActions;

	QHash< ShortcutTarget, int > qmCurrentTargets;
	/// A map that contains information about the currently active
	/// shout/whisper targets. The mapping is between a List of
	/// ShortcutTargets that are all triggered together and the
	/// target ID for this specific combination of ShortcutTargets.
	/// The target ID is what the server uses to identify this specific
	/// set of ShortcutTargets.
	QHash< QList< ShortcutTarget >, int > qmTargets;
	/// This is a map between all target IDs the client will ever use
	/// and a helper-number (see iTargetCounter).
	QMap< int, int > qmTargetUse;
	Channel *mapChannel(int idx) const;
	/// This is a pure helper number whose job is to always be increased
	/// if a new VoiceTarget is needed. It will be used as the helper
	/// number in qmTargetUse.
	int iTargetCounter;
	QMap< unsigned int, UserInformation * > qmUserInformations;

	std::unique_ptr< PositionalAudioViewer > m_paViewer;

	PTTButtonWidget *qwPTTButtonWidget;

	MUComboBox *qcbTransmitMode;
	QAction *qaTransmitMode;
	QAction *qaTransmitModeSeparator;

	Search::SearchDialog *m_searchDialog = nullptr;

	qt_unique_ptr< MenuLabel > m_localVolumeLabel;
	qt_unique_ptr< UserLocalVolumeSlider > m_userLocalVolumeSlider;
	qt_unique_ptr< ListenerVolumeSlider > m_listenerVolumeSlider;

	std::stack< unsigned int > m_previousChannels;
	std::optional< unsigned int > m_movedBackFromChannel;

	static constexpr int stateVersion();

	/// Snapshot of the dock/toolbar layout - saveState()'s output, not saveGeometry()'s - taken the
	/// instant the window starts minimizing and reapplied the instant it finishes restoring. On Windows,
	/// QMainWindow's dock area layout has a known habit of recomputing splitter proportions by size hint
	/// across a minimize/restore round trip rather than preserving the exact pixel split a user last
	/// dragged a splitter to; this puts it back afterward rather than leaving whatever that round trip
	/// produced. See changeEvent()'s WindowStateChange handling.
	QByteArray m_preMinimizeDockState;

	/// Set while loadState(..., true) holds the window state crash latch; see releaseWindowStateLatch().
	bool m_windowStateLatchHeld = false;
	/// Clears the crash latch that loadState(..., true) left set, and saves the window state again. Called
	/// once the window has been shown and laid out without crashing, or on a normal close before that.
	void releaseWindowStateLatch();

	void createActions();
	void setupGui();

	/// Shows the video other participants are sharing. Created in setupGui and hidden until somebody
	/// actually shares something, so the window looks unchanged for users who never use the feature.
	VideoGrid *m_videoGrid   = nullptr;
	QDockWidget *m_videoDock = nullptr;

	/// Whether the video dock is currently shown, so its auto-sizing fires only on the hidden<->shown
	/// transition and not on every join, leave or toggle within an ongoing call.
	bool m_videoDockShown = false;

	/// Pulls OpusAudio-coded units off the same signal m_videoGrid listens to, for screen-share audio.
	VideoStreamDispatcher *m_videoStreamDispatcher = nullptr;

	/// Creates the video dock and connects it to the network.
	void setupVideoGrid();

	/// Sends and receives the local camera stream.
	VideoBroadcaster *m_videoBroadcaster = nullptr;
	QAction *m_shareCameraAction         = nullptr;

	/// Creates the share-camera action and its wiring.
	void setupVideoBroadcast();

	/// The camera settings the running camera share was started with. A share reads them once, when it
	/// starts, so a change made in Settings or the Video Wizard while it runs is compared against these.
	struct CameraShareSettings {
		QString device;
		int width     = 0;
		int height    = 0;
		int framerate = 0;
		int bitrate   = 0;

		static CameraShareSettings from(const Settings &settings);
		bool operator==(const CameraShareSettings &other) const = default;
	};
	CameraShareSettings m_cameraShareSettings;
	/// Restarts a running camera share whose settings have changed since it started, so that choosing a
	/// different camera takes effect straight away rather than the next time the camera is turned on.
	void applyCameraSettings();

	/// Hands out non-colliding starting stream ids across every broadcaster this session runs at once
	/// (camera, screen video, screen audio). See VideoBroadcaster::setNextStreamID for why this has to be
	/// centralised rather than left to each broadcaster to pick its own.
	std::uint32_t m_nextVideoStreamID = 0;
	std::uint32_t allocateStreamID() { return m_nextVideoStreamID++; }
	void announceVideoResize(VideoBroadcaster *broadcaster, int sourceKind, unsigned int previousID,
							 unsigned int streamID, QSize size);
	/// Applies the codec and screen-share settings to m_screenVideoBroadcaster before it starts.
	void configureScreenBroadcaster(const Settings &settings);
	bool m_screenAwaitingFrame = false;
	int m_screenSourceKind     = 2; // VideoState::Display

	QAction *m_videoWizardAction = nullptr;

	/// Sends the local screen share's picture and, if the user chose to include it, its audio. Two
	/// separate broadcasters rather than one: a picture and an audio stream are unrelated media as far as
	/// VideoBroadcaster's own machinery is concerned, and ScreenAudioBroadcaster's encode path (Opus, not
	/// a picture codec) has nothing in common with VideoBroadcaster's beyond the wire envelope they both
	/// happen to emit.
	VideoBroadcaster *m_screenVideoBroadcaster       = nullptr;
	ScreenAudioBroadcaster *m_screenAudioBroadcaster = nullptr;
	QAction *m_shareScreenAction                     = nullptr;

	/// Creates the share-screen action and its wiring.
	void setupScreenShare();

	/// Holds off the screen saver per the "Keep the screen awake" video setting.
	ScreenAwake *m_screenAwake = nullptr;
	void setupScreenAwake();
	void updateScreenAwake();

	/// The volume each sender's screen-share audio should play at, as last set from that sender's tile.
	/// Handed to AudioOutput with every packet, because AudioOutput owns the buffers and creates them on the
	/// first packet - after the slider may have moved, and again whenever audio restarts. This class keeps
	/// only these preferences, never a pointer to a buffer.
	std::unordered_map< unsigned int, float > m_screenShareVolumes;

	/// No-op if (senderSession, streamID) is not currently a screen-share audio stream - callers do not
	/// need to know whether a given ending stream was one before asking this to check. Goes through
	/// AudioOutput::removeScreenShare(); there is no buffer pointer here to free.
	void removeScreenShareAudioBuffer(unsigned int senderSession, unsigned int streamID);
	/// Subscribes to a sender's screen-share audio exactly while one of their screen shares is watched.
	void syncScreenShareAudioSubscription(unsigned int senderSession);
	/// Linux: starts and announces the share's audio if the share picker asked for it.
	/// Must run before the picture is announced. @p sourceKind is a MumbleProto::VideoState::SourceKind.
	void startScreenShareAudio(int sourceKind);
	/// Linux: the share picker's audio choice for the share being started (see LinuxSharePickerDialog).
	/// On by default, so a headless rig's mock share still carries real audio.
	bool m_shareAudioWanted = true;
	/// Linux: share only this application's sound; empty for everything but Mumble.
	QString m_shareAudioApplicationKey;
	QString m_shareAudioApplicationName;
	/// Set when a connection dropped while sharing and a reconnect is pending: the shares are kept running
	/// and reannounceSharesAfterReconnect() announces them again once the new connection is synchronised.
	bool m_sharesSurvivingReconnect = false;
	/// Stops camera, screen and screen-audio capture without announcing anything (there is no connection).
	void stopAllSharesLocally();
	/// For a connection the user starts while shares wait to resume (m_sharesSurvivingReconnect): they are
	/// kept only if it goes back to the server that dropped, as the same user. Anything else stops them, so a
	/// share is never announced on a server the user did not choose to share on.
	void keepSurvivingSharesOnlyFor(const QString &host, unsigned short port, const QString &user);
	void reannounceSharesAfterReconnect();
	/// Whether the server this client is connected to speaks video, as its first ServerConfig said (see
	/// Feature in Mumble.proto). False until that arrives, and between connections, so every video control
	/// stays disabled until the server has said it supports video.
	bool m_serverSpeaksVideo = false;
	/// Whether this connection's first ServerConfig has been seen. Later ones are partial updates, whose
	/// missing features field means "unchanged", never "disabled".
	bool m_serverConfigSeen = false;
	/// ServerConfig.max_video_bandwidth in bits per second, 0 while the server has set no limit.
	unsigned int m_serverMaxVideoBandwidth = 0;
	/// The connected server's display name (Settings::qsLastServer, captured at connect), shown in the window
	/// title as "Mumble - <name>". Empty while disconnected. Set in serverConnected(), cleared in
	/// serverDisconnected().
	QString m_connectedServerName;
	/// Settles, once the server has said, whether this connection has video and how its UDP is framed.
	void setServerSpeaksVideo(bool speaks);
	/// Share actions are enabled only where they can do something: to start one, on a server that speaks
	/// video; to stop one, whenever it is running, connected or not.
	void refreshShareActions();
	/// A bitrate in kbit/s, lowered to the server's ServerConfig.max_video_bandwidth if it sets one.
	unsigned int clampToServerVideoBandwidth(unsigned int kbps) const;
	/// What this client was watching when its connection dropped, as (sender identity, source kind): a
	/// reconnect gives everyone new session numbers, so the sender is remembered by certificate hash (or
	/// name). A matching announcement before m_resumeWatchDeadlineMsec is watched again automatically.
	std::vector< std::pair< QString, int > > m_resumeWatchAfterReconnect;
	qint64 m_resumeWatchDeadlineMsec = 0;
	static QString videoSenderIdentity(const ClientUser *user);
	/// Screen-share audio streams this client is subscribed to, keyed by screenShareAudioKey() - so
	/// syncScreenShareAudioSubscription() only ever sends a change.
	std::unordered_map< std::uint64_t, bool > m_subscribedScreenAudio;
	/// Unsubscribes this client sent for screen-share audio and the server has not echoed yet. The echo is
	/// a subscribe=false like a refusal; without this count it would be taken for one and the stream
	/// forgotten, so that watching later had no audio stream left to subscribe to.
	std::unordered_map< std::uint64_t, unsigned int > m_pendingScreenAudioUnsubscribes;
	/// Forgets subscription bookkeeping for one audio stream, or every stream of a sender.
	void forgetScreenAudioSubscription(unsigned int senderSession, std::optional< unsigned int > streamID);

	/// Removes every screen-share audio buffer belonging to a sender, whatever its stream id - used when
	/// the sender disconnects and no per-stream end message will arrive.
	void removeScreenShareAudioBuffersForSender(unsigned int senderSession);

	/// Drops every tile, dispatcher entry and screen-share audio buffer belonging to a session that is no
	/// longer on the server, whether or not anything ever told us it left. Polled, as the backstop to
	/// msgUserRemove()'s own cleanup - see the implementation for why presence, rather than silence or a
	/// message, is the only signal that settles this for a sender whose client crashed.
	void pruneDepartedVideoSenders();

	/// Applies a per-tile volume slider's value to whichever screen-share audio buffer(s) belong to this
	/// sender. Sender-keyed rather than stream-keyed, same reasoning as removeScreenShareAudioBuffersForSender.
	void setScreenShareVolumeForSender(unsigned int senderSession, float multiplier);

	/// "Who is watching your screen". Nothing on the server tracks it, so each viewer's client tells the
	/// sender itself, through the server's ordinary plugin-data relay: whether it is watching a stream, and
	/// at what volume it plays a share's audio. Clients without this ignore the messages.
	static constexpr const char *WATCH_REPORT_DATA_ID = "mumble-video/watch";
	/// Viewer side: tells a sender whether this client is watching one of its streams, and how loud.
	void sendWatchReport(unsigned int senderSession, unsigned int streamID, bool watching);
	/// Viewer side: if this client reported watching the stream, reports that it stopped. For a stream taken
	/// away rather than unwatched (it ended here, or the subscription was withdrawn).
	void stopReportingWatching(unsigned int senderSession, unsigned int streamID);
	/// Sender side: a report from a viewer. False if the data was not a watch report.
	bool handleWatchReport(unsigned int viewerSession, const std::string &dataID, const std::string &data);
	/// Sender side: shows the current viewers of this client's own streams on their tiles.
	void refreshOwnViewers();
	/// Own stream id -> (viewer session -> volume percent, -1 for none).
	std::unordered_map< unsigned int, std::map< unsigned int, int > > m_ownStreamViewers;
	/// Viewer side: the streams this client reported watching, keyed by screenShareAudioKey(), so a
	/// volume change can be reported to the senders it concerns.
	std::set< std::uint64_t > m_reportedWatching;
	/// Senders whose volume changed since the last report: a slider drag is reported once it settles, not
	/// at every step - the server allows only a few plugin messages a second.
	std::set< unsigned int > m_volumeReportPending;
	QTimer *m_volumeReportTimer = nullptr;

	/// Plays the "started watching" / "stopped watching" sounds for this client's screen share, by comparing
	/// who watches it now (m_ownStreamViewers, from the viewers' watch reports) with who did. Called from
	/// refreshOwnViewers(), which every change goes through - a report, a viewer leaving the server, the share
	/// starting or stopping.
	void updateScreenShareViewerSounds();
	/// Forgets who was watching without making a sound: the share ended, or the connection dropped.
	void resetScreenShareViewerSounds();
	/// Viewers of the current screen share that a "started watching" sound has been played for and a
	/// "stopped watching" one has not.
	std::set< unsigned int > m_screenShareSoundViewers;
	/// Viewers who disappeared just after the share's stream id changed (a resize re-subscribes everyone to a
	/// new id), and the time their "stopped watching" sound is due unless they come back first.
	std::map< unsigned int, qint64 > m_screenShareLeavingViewers;
	/// When this client's screen-share stream id last changed - see m_screenShareLeavingViewers.
	qint64 m_screenShareStreamChangedMsec = 0;
	QTimer *m_screenShareViewerSoundTimer = nullptr;
	/// How long after the stream id changes a viewer may vanish and come back without being announced as
	/// leaving and joining again.
	static constexpr qint64 SCREEN_SHARE_RESUBSCRIBE_GRACE_MSEC = 2500;

	/// Video congestion control. One controller per active outgoing stream (camera, screen), keyed by
	/// stream id, driven once a second by m_videoCongestionTimer: as a sender it folds the viewers' loss
	/// feedback into the encoder bitrate; as a viewer the same tick reports this client's own reception loss
	/// back to each stream's sender. m_videoLossSnapshot holds the previous (completed, expired) unit counts
	/// per watched stream so the report can be a delta.
	std::map< unsigned int, VideoCongestionController > m_videoCongestion;
	std::map< std::uint64_t, std::pair< std::uint64_t, std::uint64_t > > m_videoLossSnapshot;
	QTimer *m_videoCongestionTimer = nullptr;
	void onVideoCongestionTick();
	/// The controller for an outgoing stream if one is live, else nullptr (they are created in the tick).
	VideoCongestionController *congestionControllerForStreamId(unsigned int streamID);

	static std::uint64_t screenShareAudioKey(unsigned int senderSession, unsigned int streamID) {
		return (static_cast< std::uint64_t >(senderSession) << 32) | streamID;
	}

	/// When a keyframe was last requested from each (sender, stream), so a stuck decoder asks at most
	/// once per interval rather than on every failing unit. Keyed by screenShareAudioKey().
	std::unordered_map< std::uint64_t, qint64 > m_lastKeyframeRequestMsec;
	/// A resize handle in the bottom-right corner. Wayland compositors draw no server-side frame for
	/// Qt windows (GNOME never does), leaving only Qt's own thin client-side border to grab, which in
	/// practice means the window cannot be resized by dragging at all. QSizeGrip asks the compositor
	/// for an interactive resize, which works everywhere.
	QSizeGrip *m_sizeGrip = nullptr;

	static constexpr qint64 KEYFRAME_REQUEST_INTERVAL_MSEC = 1000;

public slots:
	/// Opens the guided video setup.
	void openVideoWizardDialog();

protected:
public slots:
	/// Starts or stops sharing the local camera, and tells the server either way.
	void toggleCameraShare(bool share);

	/// Starts or stops sharing the local screen (and, if chosen, its audio), and tells the server either
	/// way. Opens ScreenSharePickerDialog to ask what to share when starting; unlike the camera there is
	/// no sensible default to fall back to.
	void toggleScreenShare(bool share);

	/// Remote control (`mumble rpc sharescreen` and friends): drives the Share Screen / Share Camera
	/// actions exactly as a click does. @p mode is 1 to share, 0 to stop, -1 to toggle.
	void remoteShareScreen(int mode);
	void remoteShareCamera(int mode);
	/// Remote control (`mumble rpc watchall` / `unwatchall`): watch or stop watching every advertised stream.
	void remoteWatchAll(bool watching);
	/// A viewer's retransmission request for one of our streams (see ServerHandler::videoNackReceived).
	void onVideoNackReceived(const QByteArray &serializedNack);

	/// One Opus packet belonging to some sender's screen-share audio, forwarded from
	/// VideoStreamDispatcher::opusUnitReceived. Hands it to AudioOutput::addScreenShareUnit(), which finds
	/// or creates that (sender, stream)'s AudioOutputScreenShare and feeds it.
	void onScreenShareOpusUnitReceived(unsigned int senderSession, unsigned int streamID, quint64 sequence,
									   const QByteArray &opusPacket);

	void updateWindowTitle();
	/// updateToolbar updates the state of the toolbar depending on the current
	/// window layout setting.
	/// If the window layout setting is 'custom', the toolbar is made movable. If the
	/// window layout is not 'custom', the toolbar is locked in place at the top of
	/// the MainWindow. With reposition false only the movable flag is updated and the toolbar stays where
	/// it is in the layout.
	void updateToolbar(bool reposition = true);
	void updateFavoriteButton();
	void customEvent(QEvent *evt) Q_DECL_OVERRIDE;
	void findDesiredChannel();
	/// arrangeLayout false leaves the log and chat docks and the toolbar where they are, instead of putting
	/// them back where the chosen window layout has them; setupGui() passes it right after a saved layout was
	/// restored.
	void setupView(bool toggle_minimize = true, bool arrangeLayout = true);
	void closeEvent(QCloseEvent *e) Q_DECL_OVERRIDE;
	void resizeEvent(QResizeEvent *e) Q_DECL_OVERRIDE;

	void hideEvent(QHideEvent *e) Q_DECL_OVERRIDE;
	void showEvent(QShowEvent *e) Q_DECL_OVERRIDE;
	void changeEvent(QEvent *e) Q_DECL_OVERRIDE;
	void keyPressEvent(QKeyEvent *e) Q_DECL_OVERRIDE;

	QMenu *createPopupMenu() Q_DECL_OVERRIDE;

	bool handleSpecialContextMenu(const QUrl &url, const QPoint &pos_, bool focus = false);
	Channel *getContextMenuChannel();
	ClientUser *getContextMenuUser();
	ContextMenuTarget getContextMenuTargets();

	void autocompleteUsername();

public slots:
	void on_qmServer_aboutToShow();
	void on_qaServerConnect_triggered(bool autoconnect = false);
	void on_qaServerDisconnect_triggered();
	void on_qaServerBanList_triggered();
	void on_qaServerUserList_triggered();
	void on_qaServerInformation_triggered();
	void on_qaServerTexture_triggered();
	void on_qaServerTextureRemove_triggered();
	void on_qaServerTokens_triggered();
	void on_qmSelf_aboutToShow();
	void on_qaSelfComment_triggered();
	void on_qaSelfRegister_triggered();
	void qcbTransmitMode_activated(int index);
	void updateTransmitModeComboBox(Settings::AudioTransmit newMode);
	void qmUser_aboutToShow();
	void qmListener_aboutToShow();
	void on_qaUserCommentReset_triggered();
	void on_qaUserTextureReset_triggered();
	void on_qaUserCommentView_triggered();
	void on_qaUserKick_triggered();
	void on_qaUserBan_triggered();
	void on_qaUserMute_triggered();
	void on_qaUserDeaf_triggered();
	void on_qaSelfPrioritySpeaker_triggered();
	void on_qaUserPrioritySpeaker_triggered();
	void on_qaUserLocalIgnore_triggered();
	void on_qaUserLocalIgnoreTTS_triggered();
	void on_qaUserLocalMute_triggered();
	void on_qaUserLocalNickname_triggered();
	void on_qaUserTextMessage_triggered();
	void on_qaUserRegister_triggered();
	void on_qaUserInformation_triggered();
	void on_qaUserFriendAdd_triggered();
	void on_qaUserFriendRemove_triggered();
	void on_qaUserFriendUpdate_triggered();
	void qmChannel_aboutToShow();
	void on_qaChannelJoin_triggered();
	void on_qaUserJoin_triggered();
	void on_qaUserMove_triggered();
	void on_qaChannelListen_triggered();
	void on_qaChannelAdd_triggered();
	void on_qaChannelRemove_triggered();
	void on_qaChannelACL_triggered();
	void on_qaChannelLink_triggered();
	void on_qaChannelUnlink_triggered();
	void on_qaChannelUnlinkAll_triggered();
	void on_qaChannelSendMessage_triggered();
	void on_qaChannelHide_triggered();
	void on_qaChannelPin_triggered();
	void on_qaChannelCopyURL_triggered();
	void on_qaAudioReset_triggered();
	void on_qaAudioMute_triggered();
	void on_qaAudioDeaf_triggered();
	void on_qaRecording_triggered();
	void on_qaAudioTTS_triggered();
	void on_qaAudioUnlink_triggered();
	void on_qaAudioStats_triggered();
	void on_qaConfigDialog_triggered();
	void on_qaConfigHideFrame_triggered();
	void on_qmConfig_aboutToShow();
	void on_qaConfigMinimal_triggered();
	void on_qaConfigHideOthersVideo_triggered();
	void on_qaConfigCert_triggered();
	void on_qaAudioWizard_triggered();
	void on_qaDeveloperConsole_triggered();
	void on_qaPositionalAudioViewer_triggered();
	void on_qaHelpWhatsThis_triggered();
	void on_qaHelpAbout_triggered();
	void on_qaHelpAboutQt_triggered();
	void on_qaHelpVersionCheck_triggered();
	void on_qaQuit_triggered();
	void on_qteChat_tabPressed();
	void on_qteChat_backtabPressed();
	void on_qteChat_ctrlSpacePressed();
	void on_qtvUsers_customContextMenuRequested(const QPoint &mpos, bool usePositionForGettingContext = true);
	void on_qteLog_customContextMenuRequested(const QPoint &pos);
	void on_qteLog_anchorClicked(const QUrl &);
	void on_qteLog_highlighted(const QUrl &link);
	void on_PushToTalk_triggered(bool, QVariant);
	void on_PushToMute_triggered(bool, QVariant);
	void on_VolumeUp_triggered(bool, QVariant);
	void on_VolumeDown_triggered(bool, QVariant);
	void on_gsMuteSelf_down(QVariant);
	void on_gsDeafSelf_down(QVariant);
	void on_gsWhisper_triggered(bool, QVariant);
	void addTarget(ShortcutTarget *);
	void removeTarget(ShortcutTarget *);
	void on_gsListenChannel_triggered(bool, QVariant);
	void on_gsCycleTransmitMode_triggered(bool, QVariant);
	void on_gsToggleMainWindowVisibility_triggered(bool, QVariant);
	void on_gsTransmitModePushToTalk_triggered(bool, QVariant);
	void on_gsTransmitModeContinuous_triggered(bool, QVariant);
	void on_gsTransmitModeVAD_triggered(bool, QVariant);
	void on_gsSendTextMessage_triggered(bool, QVariant);
	void on_gsSendClipboardTextMessage_triggered(bool, QVariant);
	void on_gsToggleTalkingUI_triggered(bool, QVariant);
	void on_gsToggleSearch_triggered(bool, QVariant);
	void on_gsServerConnect_triggered(bool, QVariant);
	void on_gsServerDisconnect_triggered(bool, QVariant);
	void on_gsServerInformation_triggered(bool, QVariant);
	void on_gsServerTokens_triggered(bool, QVariant);
	void on_gsServerUserList_triggered(bool, QVariant);
	void on_gsServerBanList_triggered(bool, QVariant);
	void on_gsSelfPrioritySpeaker_triggered(bool, QVariant);
	void on_gsRecording_triggered(bool, QVariant);
	void on_gsSelfComment_triggered(bool, QVariant);
	void on_gsServerTexture_triggered(bool, QVariant);
	void on_gsServerTextureRemove_triggered(bool, QVariant);
	void on_gsSelfRegister_triggered(bool, QVariant);
	void on_gsAudioStats_triggered(bool, QVariant);
	void on_gsConfigDialog_triggered(bool, QVariant);
	void on_gsAudioWizard_triggered(bool, QVariant);
	void on_gsConfigCert_triggered(bool, QVariant);
	void on_gsAudioTTS_triggered(bool, QVariant);
	void on_gsHelpAbout_triggered(bool, QVariant);
	void on_gsHelpAboutQt_triggered(bool, QVariant);
	void on_gsHelpVersionCheck_triggered(bool, QVariant);
	void on_gsTogglePositionalAudio_triggered(bool, QVariant);
	void on_gsMoveBack_triggered(bool, QVariant);
	void on_gsCycleListenerAttenuationMode_triggered(bool, QVariant);
	void on_gsListenerAttenuationUp_triggered(bool, QVariant);
	void on_gsListenerAttenuationDown_triggered(bool, QVariant);
	void on_gsAdaptivePush_triggered(bool, QVariant);

	void on_Reconnect_timeout();
	void on_qaTalkingUIToggle_triggered();
	void voiceRecorderDialog_finished(int);
	void qtvUserCurrentChanged(const QModelIndex &, const QModelIndex &);
	void serverConnected();
	void serverDisconnected(QAbstractSocket::SocketError, QString reason);
	void resolverError(QAbstractSocket::SocketError, QString reason);
	void viewCertificate(bool);
	void openUrl(const QUrl &url);
	void context_triggered();
	void updateTarget();
	void updateMenuPermissions();
	void on_muteCuePopup_triggered();
	/// Handles state changes like talking mode changes and mute/unmute
	/// or priority speaker flag changes for the gui user
	void userStateChanged();
	void on_channelStateChanged(Channel *channel, bool forceUpdateTree);
	void destroyUserInformation();
	void sendChatbarMessage(QString msg);
	void sendChatbarText(QString msg, bool plainText = false);
	void pttReleased();
	void whisperReleased(QVariant scdata);
	void onResetAudio();
	void showRaiseWindow();
	void on_qaFilterToggle_triggered();
	/// Opens a save dialog for the image referenced by qtcSaveImageCursor.
	void saveImageAs();
	/// Returns the path to the user's image directory, optionally with a
	/// filename included.
	QString getImagePath(QString filename = QString()) const;

	/// Shows a dialog with the image from the context menu as a QPixmap
	void showImageDialog();
	/// Updates the user's image directory to the given path (any included
	/// filename is discarded).
	void updateImagePath(QString filepath) const;
	void setTransmissionMode(Settings::AudioTransmit mode);
	/// Sets the local user's mute state
	///
	/// @param mute Whether to mute the user
	void setAudioMute(bool mute);
	/// Sets the local user's deaf state
	///
	/// @param deaf Whether to deafen the user
	void setAudioDeaf(bool deaf);
	// Callback the search action being triggered
	void on_qaSearch_triggered();
	void toggleSearchDialogVisibility();
	/// Enables or disables the recording feature
	void enableRecording(bool recordingAllowed);
	/// Invokes OS native window highlighting
	void highlightWindow();
	void on_user_moved(unsigned int sessionID, const std::optional< unsigned int > &prevChannelID,
					   unsigned int newChannelID);
	void on_qaMoveBack_triggered();
signals:
	/// Signal emitted when the server and the client have finished
	/// synchronizing (after a new connection).
	void serverSynchronized();
	/// Signal emitted whenever a user adds a new ChannelListener
	void userAddedChannelListener(ClientUser *user, Channel *channel);
	/// Signal emitted whenever a user removes a ChannelListener
	void userRemovedChannelListener(ClientUser *user, Channel *channel);
	void transmissionModeChanged(Settings::AudioTransmit newMode);

	/// Signal emitted when the local user changes their talking status either actively or passively
	void talkingStatusChanged();

	/// Signal when channel state has been changed
	void channelStateChanged(Channel *channel, bool forceUpdateTree);

	/// Signal emitted when the connection was terminated and all cleanup code has been run
	void disconnectedFromServer();

	/// Signal emitted when the window manager notifies the Mumble MainWindow that the application was just minimized
	void windowMinimized();
	/// Signal emitted when the user requested to toggle the MainWindow visibility
	void windowVisibilityToggled();
	/// Signal emitted whenever the Mumble MainWindow regains the active state from the window manager
	void windowActivated();

public:
	MainWindow(QWidget *parent);
	~MainWindow() Q_DECL_OVERRIDE;

	// Implementation in Messages.cpp
#define PROCESS_MUMBLE_TCP_MESSAGE(name, value) void msg##name(const MumbleProto::name &);
	MUMBLE_ALL_TCP_MESSAGES
#undef PROCESS_MUMBLE_TCP_MESSAGE
	void removeContextAction(const MumbleProto::ContextActionModify &msg);
	/// Logs a message that an action could not be saved permanently because
	/// the user has no certificate and can't be reliably identified.
	///
	/// @param actionName  The name of the action that has been executed.
	/// @param p  The user on which the action was performed.
	void logChangeNotPermanent(const QString &actionName, ClientUser *const p) const;

	void openServerConnectDialog(bool autoconnect = false);
	void disconnectFromServer();
	void addServerAsFavorite();
	void openServerInformationDialog();
	void openServerTokensDialog();
	void openServerUserListDialog();
	void openServerBanListDialog();
	void toggleSelfPrioritySpeaker();
	void recording();
	void openSelfCommentDialog();
	void changeServerTexture();
	void removeServerTexture();
	void selfRegister();
	void openAudioStatsDialog();
	void openConfigDialog();
	void openAudioWizardDialog();
	void openCertWizardDialog();
	void enableAudioTTS(bool enable);
	void openAboutDialog();
	void openAboutQtDialog();
	void versionCheck();
	void enablePositionalAudio(bool enable);
};

#endif
