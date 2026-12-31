#pragma once

#include "AuxEngineFacade.h"
#include "GraphicsManager.h"

#include <QAudioDevice>
#include <QAudioSink>
#include <QBuffer>
#include <QCloseEvent>
#include <QDateTime>
#include <QElapsedTimer>
#include <QMainWindow>
#include <QPointer>
#include <QRect>
#include <QByteArray>
#include <QStringDecoder>
#include <QStringList>
#include <QTimer>
#include <QVector>
#include <array>
#include <chrono>
#include <deque>
#include <map>
#include <memory>
#include <vector>

class QListWidget;
class QListWidgetItem;
class QAudioSource;
class QMediaPlayer;
class QIODevice;
class QProcess;
class QTreeWidget;
class QTreeWidgetItem;
class QAction;
class QMenu;
class QSplitter;
class QTabWidget;
class QToolButton;
class QFileSystemWatcher;
class AudioCaptureSink;
class CommandConsole;
class WindowBackendDispatcher;
class SignalGraphWindow;
class SignalTableWindow;
class StructMembersWindow;
class CellMembersWindow;
class TextObjectWindow;
class UdfDebugWindow;

class MainWindow : public QMainWindow {
  Q_OBJECT
public:
  MainWindow();
  ~MainWindow() override;
  bool handleGraphicsBackendEvent(const auxGraphicsEvent& event, std::string& err);
  std::uint64_t currentGraphicsFigureId() const;
  std::uint64_t currentGraphicsAxesId() const;
  std::uint64_t createGraphicsFigure(std::string& err);
  std::uint64_t createGraphicsFigureFromHandle(std::uint64_t handleId, std::string& err);
  std::uint64_t createGraphicsFigureAtPos(const std::array<double, 4>& pos, std::string& err);
  std::uint64_t createGraphicsNamedFigure(const std::string& sourcePath, std::string& err);
  std::uint64_t createGraphicsPlot(std::uint64_t targetHandleId, AuxObj obj, const std::string& sourceExpr, const std::string& styleText, std::string& err);
  std::uint64_t createGraphicsLine(std::uint64_t targetHandleId, AuxObj xObj, AuxObj yObj, std::string& err);
  std::uint64_t createGraphicsAxes(std::string& err);
  std::uint64_t createGraphicsAxesFromHandle(std::uint64_t handleId, std::string& err);
  std::uint64_t createGraphicsAxesAtPos(const std::array<double, 4>& pos, std::string& err);
  bool deleteGraphicsHandle(std::uint64_t handleId, std::string& err);
  bool repaintGraphicsHandle(std::uint64_t handleId, std::string& err);
  bool startStreamPlayback(std::uint64_t handleId, const std::string& source, std::string& err);
  bool startPlaybackHandle(std::uint64_t handleId, AuxObj obj, int repeatCount, bool reuseExistingHandle, std::string& err,
                           const auxPlaybackCallbackSpec* callback = nullptr, int deviceId = 0);
  bool controlPlaybackHandle(std::uint64_t handleId, auxPlaybackCommand command, std::string& err);
  bool startAsyncRecordHandle(std::uint64_t handleId, const auxAsyncRecordSpec& spec, std::string& err);
  bool controlAsyncRecordHandle(std::uint64_t handleId, auxRecordCommand command, std::string& err);
  bool recordAudio(int deviceId,
                   int sampleRate,
                   int channelCount,
                   double durationMs,
                   auxRecordResult& result,
                   std::string& err);

signals:
  void runtimeHandleMembersChanged();

protected:
  bool eventFilter(QObject* watched, QEvent* event) override;
  void closeEvent(QCloseEvent* event) override;

private:
  enum class WindowKind {
    Graph,
    Table,
    Text,
  };

  struct ScopedWindow {
    QString varName;
    bool variableBacked = true;
    auxContext* scope = nullptr;
    WindowKind kind = WindowKind::Graph;
    QPointer<QWidget> window;
  };

  struct ObjectUndoCheckpoint {
    QString label;
    QStringList userVars;
    QStringList checkpointVars;
    QString destination;  // Empty for full workspace checkpoints.
  };

  void buildUi();
  void buildMenus();
  void connectSignals();

  // Console lines starting with '#' are OS shell commands (auxlab2 only). A submission is split
  // into shell and AUX segments that run in order, stopping at the first failure.
  struct CommandSegment {
    bool isShell = false;
    QString text;  // shell: the command after '#'; AUX: the code lines between shell lines
  };

  void runCommand(const QString& cmd, bool addToHistory = true);
  void runCommandInternal(const QString& cmd, bool addToHistory, bool allowUndoCheckpoint);
  bool splitShellSegments(const QString& cmd, std::vector<CommandSegment>& segments, QString& err) const;
  void runNextCommandSegment();
  void finishCommandSegments();
  bool runBuiltinShellCommand(const QString& shellCmd, QString& output, bool& ok);
  bool changeWorkingDirectory(const QString& arg, QString& output);
  void startShellProcess(const QString& shellCmd);
  void interruptShellProcess();
  bool isUndoCommand(const QString& cmd) const;
  bool isRedoCommand(const QString& cmd) const;
  bool shouldCreateObjectUndoCheckpoint(const QString& cmd) const;
  bool isReservedUndoVariable(const QString& varName) const;
  QStringList userVariableNames() const;
  ObjectUndoCheckpoint captureObjectUndoCheckpoint(const QString& label, const QString& destination = {});
  void cleanupObjectUndoCheckpoint(const ObjectUndoCheckpoint& checkpoint);
  void pruneObjectUndoStack();
  void clearRedoObjectUndoStack();
  bool restoreObjectUndoCheckpoint(const ObjectUndoCheckpoint& checkpoint, QString& err);
  void undoObjectCommand();
  void redoObjectCommand();
  QString translateShorthandLines(const QString& text) const;
  QString translateShorthandLine(const QString& line) const;
  QString rewriteSelectedRangeCaptures(const QString& cmd, QString& error) const;
  QString selectedRangeCaptureExpression(const QString& varName, const QString& channelSelector = QString()) const;
  bool tryHandleGraphicsCommand(const QString& cmd, QString& output);
  void onAsyncPollTick();
  struct RecordingSession;
  void processRecordingSessions(RecordingSession* only = nullptr);
  void monitorRecording(std::uint64_t handleId);
  void finishRecordingSession(std::uint64_t handleId, bool completed);
  void syncRecordCallbackGraphicsOutputs(std::uint64_t recordHandleId);
  void updateCommandPrompt();
  void appendConsoleMessage(const QString& text);
  QString selectedVarName() const;
  QStringList selectedVarNames(QTreeWidget* box) const;
  void deleteVariablesFromBox(QTreeWidget* box);
  void showVariableContextMenu(QTreeWidget* box, const QPoint& pos);
  void refreshVariables();
  void refreshDebugView();

  void addHistory(const QString& cmd);
  void addHistoryComment(const QString& text);
  void updateHistoryItemDisplay(QListWidgetItem* item) const;
  bool isHistoryCommentItem(const QListWidgetItem* item) const;
  QString historyItemCommand(const QListWidgetItem* item) const;
  QVector<int> historyCommandRows() const;
  void addHistorySessionBanner();
  void injectCommandFromHistory(const QString& cmd, bool execute);
  void loadHistory();
  void saveHistory() const;
  void exportHistoryAsPlainText();
  void navigateHistoryFromCommand(int delta);
  void reverseSearchFromCommand();

  void openSignalGraphForSelected();
  void focusSignalGraphForSelected();
  void openSignalTableForSelected();
  void playSelectedAudioFromVarBox();
  void openSignalGraphForPath(const QString& path);
  SignalGraphWindow* createEmptyFigureWindow(const QString& title, const QRect& geometry = QRect());
  SignalGraphWindow* createSignalFigureWindow(const QString& title,
                                             const SignalDataPtr& data,
                                             bool namedPlot,
                                             const QString& sourcePath,
                                             bool variableBacked);
  bool openGraphicsPathDetail(const QString& path);
  void openPathDetail(const QString& path);
  void openPathDetailDeferred(const QString& path);
  void playAudioForPath(const QString& path);
  void openStructMembersForPath(const QString& path);
  void openCellMembersForPath(const QString& path);

  void trackWindow(const QString& varName, QWidget* window, WindowKind kind, bool variableBacked = true);
  int embeddedGraphTabIndex(SignalGraphWindow* window) const;
  QString graphTabTitle(SignalGraphWindow* window) const;
  void dockGraphWindow(SignalGraphWindow* window);
  void detachGraphWindow(SignalGraphWindow* window);
  void detachCurrentGraphTab();
  void updateFigureTabControls();
  void showFigureTabMenu(int index);
  SignalGraphWindow* findSignalGraphWindow(const QString& varName, auxContext* scope) const;
  void focusWindow(QWidget* window) const;
  void reconcileScopedWindows();
  std::vector<QWidget*> focusableScopedWindows(std::optional<WindowKind> kind = std::nullopt) const;
  void focusScopedWindowByOffset(int delta, std::optional<WindowKind> kind = std::nullopt);
  void focusScopedWindowByIndex(int oneBasedIndex);
  void toggleLastTwoScopedWindows();
  void closeAllScopedWindowsInCurrentScope();
  void closeAllScopedWindows();
  void noteScopedWindowFocus(QWidget* window);
  SignalGraphWindow* graphWindowForHandle(std::uint64_t handleId) const;
  std::optional<std::uint64_t> graphicsHandleIdForVariable(const QString& varName) const;
  std::optional<std::vector<std::uint64_t>> graphicsHandleReferenceIds(std::uint64_t handleId, const QString& prop) const;
  std::optional<std::vector<std::uint64_t>> graphicsHandlePathIds(const QString& path) const;
  std::vector<VarSnapshot> graphicsHandleMembersForId(std::uint64_t handleId) const;
  std::vector<VarSnapshot> graphicsHandleArrayMembers(const std::vector<std::uint64_t>& ids) const;
  QString graphicsHandleProperty(std::uint64_t handleId, const QString& prop) const;
  QString graphicsHandleDump(std::uint64_t handleId) const;

  bool variableSupportsSignalDisplay(const QString& varName) const;
  bool variableIsAudio(const QString& varName) const;
  bool variableIsString(const QString& varName) const;
  bool variableIsBinary(const QString& varName) const;
  bool variableIsStruct(const QString& varName) const;
  bool variableIsCell(const QString& varName) const;

  void handleDebugAction(auxDebugAction action);
  void toggleDebugWindowVisible(bool visible);
  void focusMainWindow();
  void focusDebugWindow();
  void openUdfFile();
  void openRecentUdf();
  void closeUdfFile();
  void updateRecentUdfMenu();
  void addRecentUdfFile(const QString& filePath);
  void loadRecentUdfFiles();
  void saveRecentUdfFiles() const;
  void loadPersistedRuntimeSettings();
  void savePersistedRuntimeSettings() const;
  void loadPersistedWindowLayout();
  void savePersistedWindowLayout() const;
  void applyAudioColumnVisibility();
  void startWatchingCurrentUdf();
  bool reloadCurrentUdfIfStale(const QString& reason, bool forceReload = false);
  void toggleBreakpointAtCursor();
  void setBreakpointAtLine(int lineNumber, bool enable);
  QString activeDebugUdfName() const;
  QString activeDebugFilePath() const;
  void showSettingsDialog();
  void showAboutDialog();
  void refreshPlaybackHandles();
  // Backend callbacks can outlive a command. The dispatcher outlives the engine.
  std::unique_ptr<WindowBackendDispatcher> backendDispatcher_;
  AuxEngineFacade engine_;
  GraphicsManager graphicsManager_;

  CommandConsole* commandBox_ = nullptr;
  QTreeWidget* audioVariableBox_ = nullptr;
  QTreeWidget* nonAudioVariableBox_ = nullptr;
  QListWidget* historyBox_ = nullptr;
  QTabWidget* figureTabs_ = nullptr;
  QToolButton* detachFigureButton_ = nullptr;
  int figureTabPressIndex_ = -1;
  bool figureTabPressWasCurrent_ = false;
  QPoint figureTabPressPos_;
  UdfDebugWindow* debugWindow_ = nullptr;
  QAction* showDebugWindowAction_ = nullptr;
  QAction* focusMainWindowAction_ = nullptr;
  QAction* focusDebugWindowAction_ = nullptr;
  QAction* openUdfFileAction_ = nullptr;
  QAction* openRecentQuickAction_ = nullptr;
  QAction* closeUdfFileAction_ = nullptr;
  QAction* showSettingsAction_ = nullptr;
  QAction* showAboutAction_ = nullptr;
  QAction* undoAction_ = nullptr;
  QAction* redoAction_ = nullptr;
  QAction* toggleBreakpointAction_ = nullptr;
  QAction* debugContinueAction_ = nullptr;
  QAction* debugStepOverAction_ = nullptr;
  QAction* debugStepInAction_ = nullptr;
  QAction* debugStepOutAction_ = nullptr;
  QAction* debugAbortAction_ = nullptr;
  QMenu* openRecentMenu_ = nullptr;
  QSplitter* mainSplitter_ = nullptr;
  QSplitter* variableSectionSplitter_ = nullptr;
  QFileSystemWatcher* udfFileWatcher_ = nullptr;
  QDateTime currentUdfLastModified_;
  QRect pendingDebugWindowRect_;
  bool pendingDebugWindowRectValid_ = false;
  bool appliedInitialDebugWindowRect_ = false;

  std::vector<ScopedWindow> scopedWindows_;
  mutable QPointer<QWidget> lastFocusedScopedWindow_;
  mutable QPointer<QWidget> prevFocusedScopedWindow_;

  QAudioSink* varAudioSink_ = nullptr;
  QBuffer* varAudioBuffer_ = nullptr;
  QByteArray varPcmData_;

  struct ProgressivePlot {
    QPointer<SignalGraphWindow> window;
    std::shared_ptr<const auxProgressiveAudio> source;
    size_t displayed = 0;
  };
  std::map<std::uint64_t, ProgressivePlot> progressivePlots_;
  struct PlaybackCallback {
    auxPlaybackCallbackSpec spec;
    QTimer* timer = nullptr;
    int index = 0;
    int position = 0;
  };
  struct PlaybackSession {
    std::shared_ptr<PlaybackCallback> callback;
    std::uint64_t handleId = 0;
    QAudioDevice output;
    QAudioSink* sink = nullptr;
    QIODevice* buffer = nullptr;
    QByteArray pcmData;
    int sampleRate = 0;
    int channelCount = 0;
    int totalFrames = 0;
    int repeatCount = 1;
    double durationMs = 0.0;
    std::vector<int> segmentEndFrames;
    qint64 pausedBytes = 0;
    bool paused = false;
    bool deviceStarved = false;
    int deviceUnderflows = 0;
    std::chrono::steady_clock::time_point deviceStarvedSince;
    double deviceStarvedMs = 0;
  };
  void playbackTick(std::uint64_t id);
  bool deliverPlaybackCallback(const PlaybackSession& session, int position, bool done);
  void openPlaybackSink(PlaybackSession& session);
  void updatePlaybackStats(PlaybackSession& session);
  std::map<std::uint64_t, PlaybackSession> playbackSessions_;
  std::map<std::uint64_t, QMediaPlayer*> streamPlayers_;
  void refreshStreamHandles();

  struct RecordingSession {
    void stopCapture();

    std::uint64_t handleId = 0;
    QAudioSource* source = nullptr;
    AudioCaptureSink* sink = nullptr;
    QTimer* captureMonitor = nullptr;
    QElapsedTimer lastProgress;
    qsizetype observedFrames = 0;
    bool waitingForInput = true;
    qsizetype inputLimit = 0;
    qsizetype outputLimit = 0;
    int sampleRate = 0;
    int channelCount = 0;
    int deviceId = 0;
    QString callbackName;
    int callbackIndex = 0;
    bool callbackOpenDelivered = false;
    int captureSampleRate = 0;
    int captureChannels = 0;
    int captureBytesPerSample = 0;
    int captureSampleFormat = -1;
    double durationMs = -1.0;
    double blockMs = 100.0;
    qsizetype rawBytesConsumed = 0;
    qsizetype outputFramesProduced = 0;
    std::vector<double> capturedInterleaved;
    std::vector<double> pendingConvertedInterleaved;
    std::vector<std::vector<double>> readyBlocks;
    bool active = false;
    bool paused = false;
  };

  std::map<std::uint64_t, RecordingSession> recordingSessions_;
  std::uint64_t lastStartedAsyncRecordHandle_ = 0;
  QString lastStartedAsyncRecordCallback_;

  int historyNavIndex_ = -1;
  QString historyDraft_;
  bool reverseSearchActive_ = false;
  QString reverseSearchTerm_;
  int reverseSearchIndex_ = -1;
  std::vector<ObjectUndoCheckpoint> undoStack_;
  std::vector<ObjectUndoCheckpoint> redoStack_;
  int undoCheckpointSerial_ = 0;

  std::deque<CommandSegment> pendingSegments_;
  QProcess* shellProcess_ = nullptr;
  std::unique_ptr<QStringDecoder> shellDecoder_;
  bool shellInterrupted_ = false;
  bool lastEvalFailed_ = false;
  QString previousWorkingDir_;

  QString currentUdfFilePath_;
  QString currentUdfName_;
  QStringList recentUdfFiles_;
  QTimer* asyncPollTimer_ = nullptr;
  int asyncCapturePollMs_ = 300;
  bool audioColumnVisible_[6] = {true, false, true, false, false, true};
  bool suppressWindowActivation_ = false;
};
