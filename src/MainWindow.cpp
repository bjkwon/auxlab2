#include "MainWindow.h"
#include "ProgressivePlaybackDevice.h"
#include <QAudioOutput>
#include <QMediaPlayer>
#include <QUrl>

#include "BinaryObjectWindow.h"
#include "CellMembersWindow.h"
#include "CommandConsole.h"
#include "BuildInfo.h"
#include "SignalGraphWindow.h"
#include "SignalTableWindow.h"
#include "StructMembersWindow.h"
#include "TextObjectWindow.h"
#include "UdfDebugWindow.h"

#include <QAbstractItemView>
#include <QAudioDevice>
#include <QAudioFormat>
#include <QAudioSource>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QCoreApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QElapsedTimer>
#include <QEvent>
#include <QEventLoop>
#include <QFile>
#include <QFileDialog>
#include <QFileSystemWatcher>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHeaderView>
#include <QKeyEvent>
#include <QListWidget>
#include <QLabel>
#include <QMediaDevices>
#include <QMenu>
#include <QMenuBar>
#include <QMessageBox>
#include <QMouseEvent>
#include <QMutex>
#include <QMutexLocker>
#include <QIODevice>
#include <QPlainTextEdit>
#include <QPermissions>
#include <QProcess>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QSpinBox>
#include <QScreen>
#include <QStandardPaths>
#include <QStatusBar>
#include <QSplitter>
#include <QTabBar>
#include <QTabWidget>
#include <QTextStream>
#include <QTreeWidget>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWidget>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <unordered_set>

#ifndef Q_OS_WIN
#include <csignal>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <QThread>
#include <future>
#include <mutex>

class WindowBackendDispatcher {
public:
  explicit WindowBackendDispatcher(MainWindow* window) : window_(window) {}

  template <typename Call>
  auto invoke(Call call) -> decltype(call(static_cast<MainWindow*>(nullptr))) {
    if (QThread::currentThread() == window_->thread()) return call(window_);

    // AUX arguments belong to the worker until its backend call returns.
    // Dropping a queued task at shutdown releases the worker's future.
    using Result = decltype(call(window_));
    auto task = std::make_shared<std::packaged_task<Result()>>([this, call] { return call(window_); });
    auto result = task->get_future();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!receiver_) throw std::runtime_error("The AUX workbench is closing.");
      QMetaObject::invokeMethod(receiver_.get(), [task] { (*task)(); }, Qt::QueuedConnection);
    }
    task.reset();
    return result.get();
  }

  void close() {
    std::lock_guard<std::mutex> lock(mutex_);
    receiver_.reset();
  }

private:
  MainWindow* window_;
  std::mutex mutex_;
  std::unique_ptr<QObject> receiver_ = std::make_unique<QObject>();
};

namespace {
constexpr int kMaxRecentUdfFiles = 8;
constexpr int kHistoryCommandRole = Qt::UserRole + 1;
constexpr int kHistoryCountRole = Qt::UserRole + 2;
constexpr int kHistoryIsCommentRole = Qt::UserRole + 3;
constexpr uint16_t kDisplayTypebitHandle = 0x4000;
constexpr int kDefaultAsyncCapturePollMs = 300;
constexpr int kMinAsyncCapturePollMs = 5;
constexpr int kMaxAsyncCapturePollMs = 5000;
constexpr int kMaxObjectUndoCheckpoints = 20;
constexpr const char* kObjectUndoVarPrefix = "__auxlab2_undo_";

QList<QAudioDevice> audioDevices(QAudioDevice::Mode mode) {
  const bool input = mode == QAudioDevice::Input;
  auto devices = input ? QMediaDevices::audioInputs() : QMediaDevices::audioOutputs();
  // Reserve 0 for the default. Reuse its old slot so other positive IDs stay unchanged.
  const auto defaultIndex = devices.indexOf(input ? QMediaDevices::defaultAudioInput()
                                                 : QMediaDevices::defaultAudioOutput());
  if (defaultIndex > 0) {
    devices.swapItemsAt(0, defaultIndex);
  }
  return devices;
}

QAudioDevice recordingInput(int id, std::string& err) {
  const auto inputs = audioDevices(QAudioDevice::Input);
  if (inputs.isEmpty()) {
    err = "No audio input devices are available.";
    return {};
  }
  if (id < 0 || id >= inputs.size()) {
    err = "Requested audio input device is out of range. Use #audioinputs to list current IDs.";
    return {};
  }
  return inputs[id];
}

QString audioDeviceList(QAudioDevice::Mode mode) {
  const auto devices = audioDevices(mode);
  const bool input = mode == QAudioDevice::Input;
  if (devices.isEmpty()) {
    return input ? QStringLiteral("No audio input devices are available.")
                 : QStringLiteral("No audio output devices are available.");
  }
  QStringList lines{input ? QStringLiteral("Audio inputs for record(id, duration_ms, channels)")
                          : QStringLiteral("Audio outputs for play(id, audio[, repeat])")};
  for (qsizetype i = 0; i < devices.size(); ++i) {
    QString line = QStringLiteral("%1  %2").arg(i).arg(devices[i].description());
    if (i == 0) {
      line += QStringLiteral(" (default)");
    }
    lines.append(line);
  }
  return lines.join(QLatin1Char('\n'));
}

enum AudioVariableColumn {
  AudioColumnName = 0,
  AudioColumnChannels,
  AudioColumnRms,
  AudioColumnSize,
  AudioColumnIntervals,
  AudioColumnDurations,
  AudioColumnCount
};
}

class AudioCaptureSink final : public QIODevice {
public:
  explicit AudioCaptureSink(QObject* parent = nullptr) : QIODevice(parent) {}

  void openForCapture(const QAudioDevice& device, const QAudioFormat& format) {
    open(QIODevice::WriteOnly);
#ifdef Q_OS_MACOS
    // The built-in Mac microphone fades out and back in for about 180 ms
    // on both start and resume. Leave quiet audio elsewhere untouched.
    if (device.id() == "BuiltInMicrophoneDevice") {
      warmupBytes_ = format.bytesForDuration(200000);
      startupBytes_ = warmupBytes_;
    }
#else
    Q_UNUSED(device);
    Q_UNUSED(format);
#endif
  }

  bool open(OpenMode mode) override {
    warmupBytes_ = 0;
    startupBytes_ = 0;
    data_.clear();
    return QIODevice::open(mode | QIODevice::WriteOnly);
  }

  qsizetype prepareForResume() {
    QMutexLocker locker(&mutex_);
    startupBytes_ = warmupBytes_;
    return data_.size();
  }

  qsizetype capturedBytes() const {
    QMutexLocker locker(&mutex_);
    return data_.size();
  }

  QByteArray snapshot() const {
    QMutexLocker locker(&mutex_);
    return data_;
  }

protected:
  qint64 readData(char*, qint64) override { return -1; }

  qint64 writeData(const char* data, qint64 len) override {
    if (!data || len <= 0) {
      return 0;
    }
    QMutexLocker locker(&mutex_);
    const qint64 skipped = std::min(startupBytes_, len);
    startupBytes_ -= skipped;
    data_.append(data + skipped, static_cast<qsizetype>(len - skipped));
    return len;
  }

private:
  mutable QMutex mutex_;
  qint64 warmupBytes_ = 0;
  qint64 startupBytes_ = 0;
  QByteArray data_;
};

namespace {

double decodeAudioSample(QAudioFormat::SampleFormat sampleFormat, const char* ptr) {
  switch (sampleFormat) {
    case QAudioFormat::UInt8: {
      const auto sample = static_cast<unsigned char>(*ptr);
      return (static_cast<double>(sample) - 128.0) / 128.0;
    }
    case QAudioFormat::Int16: {
      qint16 sample = 0;
      std::memcpy(&sample, ptr, sizeof(sample));
      return std::clamp(static_cast<double>(sample) / 32768.0, -1.0, 1.0);
    }
    case QAudioFormat::Int32: {
      qint32 sample = 0;
      std::memcpy(&sample, ptr, sizeof(sample));
      return std::clamp(static_cast<double>(sample) / 2147483648.0, -1.0, 1.0);
    }
    case QAudioFormat::Float: {
      float sample = 0.0f;
      std::memcpy(&sample, ptr, sizeof(sample));
      return std::clamp(static_cast<double>(sample), -1.0, 1.0);
    }
    default:
      return 0.0;
  }
}

QString historyFilePath() {
  QString dir = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
  if (dir.isEmpty()) {
    dir = QDir::homePath();
  }
  QDir d(dir);
  d.mkpath(".");
  return d.filePath("auxlab2.history");
}

QString truncateDisplayText(const QString& s, int maxChars = 140) {
  if (s.size() <= maxChars) {
    return s;
  }
  return s.left(maxChars - 3) + "...";
}

QString truncateDisplayText(const std::string& s, int maxChars = 140) {
  return truncateDisplayText(QString::fromStdString(s), maxChars);
}

QString formatAudioListTime(double sec) {
  if (!std::isfinite(sec)) {
    return QStringLiteral("-");
  }
  const double absSec = std::abs(sec);
  if (absSec < 1.0) {
    return QString("%1ms").arg(sec * 1000.0, 0, 'f', 1);
  }
  if (absSec < 60.0) {
    return QString("%1s").arg(sec, 0, 'f', 1);
  }
  return QString("%1m").arg(sec / 60.0, 0, 'f', 1);
}

QString formatAudioListDuration(double sec) {
  if (!std::isfinite(sec)) {
    return QStringLiteral("-");
  }

  const qint64 totalMs = std::max<qint64>(0, static_cast<qint64>(std::llround(sec * 1000.0)));
  if (totalMs >= 60LL * 60LL * 1000LL) {
    const qint64 totalSeconds = static_cast<qint64>(std::llround(static_cast<double>(totalMs) / 1000.0));
    const qint64 hours = totalSeconds / 3600;
    const qint64 minutes = (totalSeconds % 3600) / 60;
    const qint64 seconds = totalSeconds % 60;
    return QString("%1h %2m %3s").arg(hours).arg(minutes).arg(seconds);
  }

  const qint64 minutes = totalMs / 60000;
  const qint64 seconds = (totalMs % 60000) / 1000;
  const qint64 milliseconds = totalMs % 1000;
  return QString("%1:%2:%3")
      .arg(minutes, 2, 10, QLatin1Char('0'))
      .arg(seconds, 2, 10, QLatin1Char('0'))
      .arg(milliseconds, 3, 10, QLatin1Char('0'));
}

bool channelTimelinesMatch(const ChannelData& lhs, const ChannelData& rhs) {
  if (lhs.samples.size() != rhs.samples.size() || lhs.segments.size() != rhs.segments.size()) {
    return false;
  }
  for (size_t i = 0; i < lhs.segments.size(); ++i) {
    if (lhs.segments[i].startSample != rhs.segments[i].startSample ||
        lhs.segments[i].length != rhs.segments[i].length) {
      return false;
    }
  }
  return true;
}

bool allChannelTimelinesMatch(const SignalData& data) {
  if (data.channels.size() < 2) {
    return true;
  }
  const ChannelData& first = data.channels.front();
  return std::all_of(data.channels.begin() + 1, data.channels.end(), [&first](const ChannelData& channel) {
    return channelTimelinesMatch(first, channel);
  });
}

QString audioChannelIntervalsText(const SignalData& data, const ChannelData& channel) {
  if (data.sampleRate <= 0 || channel.segments.empty()) {
    return QString();
  }
  QStringList intervals;
  for (const SignalSegment& seg : channel.segments) {
    const double startSec = data.startTimeSec + static_cast<double>(seg.startSample) / data.sampleRate;
    const double endSec = startSec + static_cast<double>(seg.length) / data.sampleRate;
    intervals.push_back(QString("(%1~%2)").arg(formatAudioListTime(startSec), formatAudioListTime(endSec)));
  }
  return intervals.join(", ");
}

QString audioChannelDurationsText(const SignalData& data, const ChannelData& channel) {
  if (data.sampleRate <= 0 || channel.segments.empty()) {
    return QString();
  }
  QStringList durations;
  for (const SignalSegment& seg : channel.segments) {
    durations.push_back(formatAudioListDuration(static_cast<double>(seg.length) / data.sampleRate));
  }
  return durations.join(", ");
}

QString audioIntervalsText(const SignalData& data) {
  if (data.channels.empty()) {
    return QString();
  }
  if (allChannelTimelinesMatch(data)) {
    return audioChannelIntervalsText(data, data.channels.front());
  }
  QStringList channels;
  for (const ChannelData& channel : data.channels) {
    channels.push_back(audioChannelIntervalsText(data, channel));
  }
  return channels.join("; ");
}

QString audioDurationsText(const SignalData& data) {
  if (data.channels.empty()) {
    return QString();
  }
  if (allChannelTimelinesMatch(data)) {
    return audioChannelDurationsText(data, data.channels.front());
  }
  QStringList channels;
  for (const ChannelData& channel : data.channels) {
    channels.push_back(audioChannelDurationsText(data, channel));
  }
  return channels.join("; ");
}

QString makeSessionBannerText() {
  return QString("// %1").arg(QDateTime::currentDateTime().toString("yyyy-MM-dd HH:mm:ss"));
}

QString variableDeleteShortcutText() {
#ifdef Q_OS_MAC
  return QStringLiteral("Cmd+Delete");
#else
  return QStringLiteral("Delete");
#endif
}

#ifdef Q_OS_MAC
constexpr Qt::KeyboardModifier kPrimaryWindowModifier = Qt::MetaModifier;
#else
constexpr Qt::KeyboardModifier kPrimaryWindowModifier = Qt::ControlModifier;
#endif

QKeySequence primaryWindowShortcut(Qt::Key key, Qt::KeyboardModifiers extra = Qt::NoModifier) {
  return QKeySequence(QKeyCombination(kPrimaryWindowModifier | extra, key));
}

QString graphicsHandleText(std::uint64_t id) {
  return id == 0 ? QStringLiteral("[]") : QString::number(id);
}

std::optional<QVector<double>> numericVectorFromAuxObj(AuxObj obj) {
  if (!obj) {
    return std::nullopt;
  }
  if (aux_is_audio(obj)) {
    return std::nullopt;
  }
  const size_t len = aux_vector_length(obj);
  if (len == 0) {
    return std::nullopt;
  }
  QVector<double> values(static_cast<qsizetype>(len));
  if (aux_copy_vector(obj, values.data(), len) != len) {
    return std::nullopt;
  }
  return values;
}

SignalDataPtr graphSignalDataForDisplay(const SignalDataPtr& data) {
  if (data->isAudio) {
    return data;
  }

  const bool hasImaginaryComponent = std::any_of(
      data->channels.begin(), data->channels.end(), [](const ChannelData& channel) {
        return !channel.imagSamples.empty() && channel.imagSamples.size() == channel.samples.size();
      });
  if (!hasImaginaryComponent) {
    return data;
  }

  SignalData graphData = *data;
  graphData.isComplex = false;
  graphData.channels.clear();
  graphData.channels.reserve(data->channels.size() * 2);

  for (const auto& channel : data->channels) {
    ChannelData realChannel;
    realChannel.samples = channel.samples;
    realChannel.segments = channel.segments;
    graphData.channels.push_back(std::move(realChannel));

    ChannelData imagChannel;
    imagChannel.samples = channel.imagSamples;
    imagChannel.segments = channel.segments;
    graphData.channels.push_back(std::move(imagChannel));
  }

  return std::make_shared<const SignalData>(std::move(graphData));
}

QByteArray buildAudioPcm16(const SignalData& sig, int& outChannelCount, int& outTotalFrames) {
  outChannelCount = std::min<int>(2, static_cast<int>(sig.channels.size()));
  const int dataFrames = sig.channels.empty() ? 0 : static_cast<int>(sig.channels.front().samples.size());
  const int sampleRate = sig.sampleRate > 0 ? sig.sampleRate : 22050;
  const int startOffsetFrames = std::max(0, static_cast<int>(std::llround(sig.startTimeSec * sampleRate)));
  outTotalFrames = startOffsetFrames + dataFrames;

  QByteArray pcm;
  pcm.resize(outTotalFrames * outChannelCount * static_cast<int>(sizeof(qint16)));
  auto* out = reinterpret_cast<qint16*>(pcm.data());
  for (int i = 0; i < outTotalFrames; ++i) {
    const int di = i - startOffsetFrames;
    for (int c = 0; c < outChannelCount; ++c) {
      const auto& src = sig.channels[static_cast<size_t>(c)].samples;
      double v = 0.0;
      if (di >= 0 && di < static_cast<int>(src.size())) {
        v = std::clamp(src[static_cast<size_t>(di)], -1.0, 1.0);
      }
      *out++ = static_cast<qint16>(std::lrint(v * 32767.0));
    }
  }
  return pcm;
}

QString nextGraphicsTempName() {
  static int counter = 1;
  return QString("__auxlab2_graphics_tmp_%1").arg(counter++);
}

bool parseMatlabPosVector(const QString& text, std::array<double, 4>& out) {
  QString t = text.trimmed();
  if (!t.startsWith('[') || !t.endsWith(']')) {
    return false;
  }
  t = t.mid(1, t.size() - 2).trimmed();
  const QStringList parts = t.split(QRegularExpression(R"([\s,;]+)"), Qt::SkipEmptyParts);
  if (parts.size() != 4) {
    return false;
  }
  bool ok = false;
  for (int i = 0; i < 4; ++i) {
    out[static_cast<size_t>(i)] = parts[i].toDouble(&ok);
    if (!ok) {
      return false;
    }
  }
  return true;
}

QRect matlabFigureRectToQt(const std::array<double, 4>& pos) {
  const QRect screen = QGuiApplication::primaryScreen() ? QGuiApplication::primaryScreen()->availableGeometry() : QRect(0, 0, 1440, 900);
  const int x = static_cast<int>(std::llround(pos[0]));
  const int width = static_cast<int>(std::llround(pos[2]));
  const int height = static_cast<int>(std::llround(pos[3]));
  const int yBottom = static_cast<int>(std::llround(pos[1]));
  const int yTop = screen.y() + screen.height() - yBottom - height;
  return QRect(x, yTop, width, height);
}

QStringList splitTopLevelArgs(const QString& text) {
  QStringList out;
  QString current;
  int paren = 0;
  int bracket = 0;
  bool inString = false;
  for (int i = 0; i < text.size(); ++i) {
    const QChar ch = text[i];
    if (ch == '"' && (i == 0 || text[i - 1] != '\\')) {
      inString = !inString;
      current += ch;
      continue;
    }
    if (!inString) {
      if (ch == '(') ++paren;
      else if (ch == ')') --paren;
      else if (ch == '[') ++bracket;
      else if (ch == ']') --bracket;
      else if (ch == ',' && paren == 0 && bracket == 0) {
        out.push_back(current.trimmed());
        current.clear();
        continue;
      }
    }
    current += ch;
  }
  if (!current.trimmed().isEmpty()) {
    out.push_back(current.trimmed());
  }
  return out;
}

const QRegularExpression kAsyncAssignment(R"(^([A-Za-z_]\w*)\s*<-)");

// Splits at top-level ',' / ';' separators. Separators inside (), [], {}, strings, or an
// if/for/while/switch/try/function ... end block are not split points, so a one-line block
// such as "for k=1:3, x++=k; end" stays one statement. A ';' stays attached to its statement
// so echo suppression is preserved.
QStringList splitTopLevelStatements(const QString& text) {
  static const QSet<QString> kBlockOpeners = {
      QStringLiteral("if"), QStringLiteral("for"), QStringLiteral("while"),
      QStringLiteral("switch"), QStringLiteral("try"), QStringLiteral("function")};
  QStringList out;
  QString current;
  int paren = 0;
  int bracket = 0;
  int brace = 0;
  int blockDepth = 0;
  bool inString = false;
  for (int i = 0; i < text.size(); ++i) {
    const QChar ch = text[i];
    if (ch == '"' && (i == 0 || text[i - 1] != '\\')) {
      inString = !inString;
      current += ch;
      continue;
    }
    if (!inString) {
      if (ch == '(') ++paren;
      else if (ch == ')') --paren;
      else if (ch == '[') ++bracket;
      else if (ch == ']') --bracket;
      else if (ch == '{') ++brace;
      else if (ch == '}') --brace;
      else if ((ch.isLetter() || ch == '_') &&
               (i == 0 || !(text[i - 1].isLetterOrNumber() || text[i - 1] == '_'))) {
        int j = i;
        while (j < text.size() && (text[j].isLetterOrNumber() || text[j] == '_')) {
          ++j;
        }
        const QString word = text.mid(i, j - i);
        const bool isMember = i > 0 && text[i - 1] == '.';
        if (!isMember && paren == 0 && bracket == 0 && brace == 0) {
          if (kBlockOpeners.contains(word)) {
            ++blockDepth;
          } else if (word == QStringLiteral("end")) {
            blockDepth = std::max(0, blockDepth - 1);
          }
        }
        current += word;
        i = j - 1;
        continue;
      }
      else if ((ch == ',' || ch == ';') && paren == 0 && bracket == 0 && brace == 0 &&
               blockDepth == 0) {
        if (ch == ';') {
          current += ch;
        }
        if (!current.trimmed().isEmpty() && current.trimmed() != QStringLiteral(";")) {
          out.push_back(current.trimmed());
        }
        current.clear();
        continue;
      }
    }
    current += ch;
  }
  if (!current.trimmed().isEmpty()) {
    out.push_back(current.trimmed());
  }
  return out;
}

// Updates block nesting (if/for/while/switch/try/function ... end) and bracket nesting across
// one line of AUX code, so '#' shell lines can be rejected inside a block. "end" inside
// brackets is an index (x(end)), and ".end"/".if" are member names; neither counts.
void scanAuxLineNesting(const QString& line, int& blockDepth, int& groupDepth) {
  static const QSet<QString> kBlockOpeners = {
      QStringLiteral("if"), QStringLiteral("for"), QStringLiteral("while"),
      QStringLiteral("switch"), QStringLiteral("try"), QStringLiteral("function")};
  bool inString = false;
  for (int i = 0; i < line.size(); ++i) {
    const QChar ch = line[i];
    if (ch == '"') {
      inString = !inString;  // "" inside a string toggles twice, which is still correct
      continue;
    }
    if (inString) {
      continue;
    }
    if (ch == '/' && i + 1 < line.size() && line[i + 1] == '/') {
      return;
    }
    if (ch == '(' || ch == '[' || ch == '{') {
      ++groupDepth;
    } else if (ch == ')' || ch == ']' || ch == '}') {
      groupDepth = std::max(0, groupDepth - 1);
    } else if (ch.isLetter() || ch == '_') {
      int j = i;
      while (j < line.size() && (line[j].isLetterOrNumber() || line[j] == '_')) {
        ++j;
      }
      const QString word = line.mid(i, j - i);
      const bool isMember = i > 0 && line[i - 1] == '.';
      if (!isMember && groupDepth == 0) {
        if (kBlockOpeners.contains(word)) {
          ++blockDepth;
        } else if (word == QStringLiteral("end")) {
          blockDepth = std::max(0, blockDepth - 1);
        }
      }
      i = j - 1;
    }
  }
}

bool isSimpleIdentifier(const QString& text) {
  static const QRegularExpression kIdentPattern(R"(^[A-Za-z_][A-Za-z0-9_]*$)");
  return kIdentPattern.match(text.trimmed()).hasMatch();
}

bool isQuotedStringLiteral(const QString& text) {
  const QString t = text.trimmed();
  return t.size() >= 2 && t.startsWith('"') && t.endsWith('"');
}

QString unquoteStringLiteral(const QString& text) {
  const QString t = text.trimmed();
  if (!isQuotedStringLiteral(t)) {
    return t;
  }
  return t.mid(1, t.size() - 2);
}

struct PlotStyleSpec {
  bool valid = true;
  bool hasColor = false;
  QColor color;
  QString marker;
  QString lineStyle = "-";
};

PlotStyleSpec parsePlotStyleString(const QString& text) {
  PlotStyleSpec spec;
  QString s = text.trimmed();
  int idx = 0;

  auto parseColor = [&](QChar ch) -> bool {
    switch (ch.toLatin1()) {
      case 'r': spec.color = Qt::red; return true;
      case 'g': spec.color = QColor(0, 160, 0); return true;
      case 'b': spec.color = Qt::blue; return true;
      case 'y': spec.color = Qt::yellow; return true;
      case 'c': spec.color = Qt::cyan; return true;
      case 'm': spec.color = Qt::magenta; return true;
      case 'h': spec.color = Qt::white; return true;
      case 'k': spec.color = Qt::black; return true;
      default: return false;
    }
  };

  if (idx < s.size() && parseColor(s[idx])) {
    spec.hasColor = true;
    ++idx;
  }

  if (idx < s.size()) {
    const QChar ch = s[idx];
    const QString markers = QStringLiteral("o+*.xsd^v<>ph");
    if (markers.contains(ch) || ch == ' ') {
      spec.marker = (ch == ' ') ? QString() : QString(ch);
      ++idx;
    }
  }

  const QString rest = s.mid(idx);
  if (rest.isEmpty()) {
    if (!spec.marker.isEmpty()) {
      spec.lineStyle = QStringLiteral("none");
    }
    return spec;
  }

  if (rest == "-" || rest == "--" || rest == ":" || rest == "-." || rest == "none") {
    spec.lineStyle = rest;
    return spec;
  }

  spec.valid = false;
  return spec;
}

std::optional<QVector<double>> extractRangeXData(const QString& expr, int expectedLength) {
  if (expectedLength <= 0) {
    return std::nullopt;
  }

  static const QRegularExpression kRange3(R"(([-+]?\d+(?:\.\d+)?)\s*:\s*([-+]?\d+(?:\.\d+)?)\s*:\s*([-+]?\d+(?:\.\d+)?))");
  static const QRegularExpression kRange2(R"(([-+]?\d+(?:\.\d+)?)\s*:\s*([-+]?\d+(?:\.\d+)?))");

  std::optional<QVector<double>> result;

  auto tryBuild = [expectedLength](double start, double step, double end) -> std::optional<QVector<double>> {
    if (std::fabs(step) < 1e-12) {
      return std::nullopt;
    }
    QVector<double> values;
    values.reserve(expectedLength);

    const double eps = std::max(1e-9, std::fabs(step) * 1e-9);
    if (step > 0) {
      for (double v = start; v <= end + eps && values.size() < expectedLength; v += step) {
        values.push_back(v);
      }
    } else {
      for (double v = start; v >= end - eps && values.size() < expectedLength; v += step) {
        values.push_back(v);
      }
    }

    if (values.size() != expectedLength) {
      return std::nullopt;
    }
    return values;
  };

  auto it3 = kRange3.globalMatch(expr);
  while (it3.hasNext()) {
    const auto match = it3.next();
    bool ok1 = false, ok2 = false, ok3 = false;
    const double start = match.captured(1).toDouble(&ok1);
    const double step = match.captured(2).toDouble(&ok2);
    const double end = match.captured(3).toDouble(&ok3);
    if (ok1 && ok2 && ok3) {
      if (auto values = tryBuild(start, step, end)) {
        result = values;
      }
    }
  }
  if (result.has_value()) {
    return result;
  }

  auto it2 = kRange2.globalMatch(expr);
  while (it2.hasNext()) {
    const auto match = it2.next();
    bool ok1 = false, ok2 = false;
    const double start = match.captured(1).toDouble(&ok1);
    const double end = match.captured(2).toDouble(&ok2);
    if (ok1 && ok2) {
      const double step = (end >= start) ? 1.0 : -1.0;
      if (auto values = tryBuild(start, step, end)) {
        result = values;
      }
    }
  }

  return result;
}

QString formatDoubleCompact(double value) {
  const double rounded = std::round(value);
  if (std::fabs(value - rounded) < 1e-9) {
    return QString::number(static_cast<long long>(rounded));
  }
  return QString::number(value, 'g', 8);
}

QString formatDoubleVector(const QVector<double>& values) {
  QStringList parts;
  parts.reserve(values.size());
  for (double value : values) {
    parts.push_back(formatDoubleCompact(value));
  }
  return QString("[%1]").arg(parts.join(' '));
}

QString formatDoubleArray2(const std::array<double, 2>& values) {
  return QString("[%1 %2]").arg(formatDoubleCompact(values[0]), formatDoubleCompact(values[1]));
}

QString formatSelectedRange(const std::optional<SignalGraphWindow::SelectedRange>& range) {
  if (!range.has_value()) {
    return QStringLiteral("[]");
  }
  return QString("[%1 %2]").arg(formatDoubleCompact(range->xStart), formatDoubleCompact(range->xEnd));
}

QString formatDoubleArray4(const std::array<double, 4>& values) {
  return QString("[%1 %2 %3 %4]").arg(formatDoubleCompact(values[0]),
                                      formatDoubleCompact(values[1]),
                                      formatDoubleCompact(values[2]),
                                      formatDoubleCompact(values[3]));
}

QString formatChildren(const std::vector<std::uint64_t>& children) {
  if (children.empty()) {
    return QStringLiteral("[]");
  }
  QStringList parts;
  parts.reserve(static_cast<int>(children.size()));
  for (std::uint64_t child : children) {
    parts.push_back(QString::number(child));
  }
  return QString("[%1]").arg(parts.join(' '));
}

QString formatColor(const QColor& color) {
  return QString("[%1 %2 %3]")
      .arg(formatDoubleCompact(color.redF()))
      .arg(formatDoubleCompact(color.greenF()))
      .arg(formatDoubleCompact(color.blueF()));
}

bool parseDoubleVectorExpr(const QString& text, QVector<double>& out) {
  QString t = text.trimmed();
  if (!t.startsWith('[') || !t.endsWith(']')) {
    return false;
  }
  t = t.mid(1, t.size() - 2).trimmed();
  const QStringList parts = t.split(QRegularExpression(R"([\s,;]+)"), Qt::SkipEmptyParts);
  if (parts.isEmpty()) {
    out.clear();
    return true;
  }
  QVector<double> values;
  values.reserve(parts.size());
  for (const QString& part : parts) {
    bool ok = false;
    const double value = part.toDouble(&ok);
    if (!ok) {
      return false;
    }
    values.push_back(value);
  }
  out = values;
  return true;
}

bool parseBoolExpr(const QString& text, bool& value) {
  const QString t = text.trimmed().toLower();
  if (t == "true" || t == "1") {
    value = true;
    return true;
  }
  if (t == "false" || t == "0") {
    value = false;
    return true;
  }
  return false;
}

std::optional<SignalData> signalDataFromNumericDisplay(const QString& text) {
  QVector<double> values;
  if (parseDoubleVectorExpr(text, values)) {
    SignalData data;
    ChannelData channel;
    channel.samples.reserve(values.size());
    for (double v : values) {
      channel.samples.push_back(v);
    }
    data.matrixRows = 1;
    data.matrixCols = static_cast<size_t>(values.size());
    data.channels.push_back(std::move(channel));
    return data;
  }

  bool ok = false;
  const double scalar = text.trimmed().toDouble(&ok);
  if (!ok) {
    return std::nullopt;
  }

  SignalData data;
  ChannelData channel;
  channel.samples.push_back(scalar);
  data.matrixRows = 1;
  data.matrixCols = 1;
  data.channels.push_back(std::move(channel));
  return data;
}

// Adapt the engine's function-pointer hooks without changing their signatures.
template <auto Hook>
struct WindowBackendHook;
template <typename R, typename... Args, R (*Hook)(void*, Args...)>
struct WindowBackendHook<Hook> {
  static R call(void* userdata, Args... args) {
    return static_cast<WindowBackendDispatcher*>(userdata)->invoke(
        [&](MainWindow* window) { return Hook(window, args...); });
  }
};

int auxlab2StartStream(void* owner, uint64_t id, const std::string& source, std::string& err) {
  return static_cast<MainWindow*>(owner)->startStreamPlayback(id, source, err);
}

int auxlab2GraphicsNotify(void* userdata, const auxGraphicsEvent& event, std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 1;
  }
  return window->handleGraphicsBackendEvent(event, errstr) ? 0 : 1;
}

std::uint64_t auxlab2CurrentFigureId(void* userdata) {
  auto* window = static_cast<MainWindow*>(userdata);
  return window ? window->currentGraphicsFigureId() : 0;
}

std::uint64_t auxlab2CurrentAxesId(void* userdata) {
  auto* window = static_cast<MainWindow*>(userdata);
  return window ? window->currentGraphicsAxesId() : 0;
}

std::uint64_t auxlab2CreateFigure(void* userdata, std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  return window->createGraphicsFigure(errstr);
}

std::uint64_t auxlab2FigureFromHandle(void* userdata, std::uint64_t handleId, std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  return window->createGraphicsFigureFromHandle(handleId, errstr);
}

std::uint64_t auxlab2FigureAtPos(void* userdata, const double pos[4], std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  if (!pos) {
    errstr = "figure() requires a position vector.";
    return 0;
  }
  return window->createGraphicsFigureAtPos({pos[0], pos[1], pos[2], pos[3]}, errstr);
}

std::uint64_t auxlab2NamedFigure(void* userdata, const char* sourceName, std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  if (!sourceName || !*sourceName) {
    errstr = "figure() requires a non-empty source name.";
    return 0;
  }
  return window->createGraphicsNamedFigure(sourceName, errstr);
}

std::uint64_t auxlab2Plot(void* userdata,
                          std::uint64_t targetHandleId,
                          AuxObj obj,
                          const char* sourceExpr,
                          const char* styleText,
                          std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  return window->createGraphicsPlot(targetHandleId,
                                    obj,
                                    sourceExpr ? std::string(sourceExpr) : std::string(),
                                    styleText ? std::string(styleText) : std::string(),
                                    errstr);
}

std::uint64_t auxlab2Line(void* userdata,
                          std::uint64_t targetHandleId,
                          AuxObj xObj,
                          AuxObj yObj,
                          std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  return window->createGraphicsLine(targetHandleId, xObj, yObj, errstr);
}

std::uint64_t auxlab2CreateAxes(void* userdata, std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  return window->createGraphicsAxes(errstr);
}

std::uint64_t auxlab2AxesFromHandle(void* userdata, std::uint64_t handleId, std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  return window->createGraphicsAxesFromHandle(handleId, errstr);
}

std::uint64_t auxlab2AxesAtPos(void* userdata, const double pos[4], std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  if (!pos) {
    errstr = "axes() requires a position vector.";
    return 0;
  }
  return window->createGraphicsAxesAtPos({pos[0], pos[1], pos[2], pos[3]}, errstr);
}

int auxlab2DeleteHandle(void* userdata, std::uint64_t handleId, std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  return window->deleteGraphicsHandle(handleId, errstr) ? 1 : 0;
}

int auxlab2RepaintHandle(void* userdata, std::uint64_t handleId, std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 graphics backend has no MainWindow owner.";
    return 0;
  }
  return window->repaintGraphicsHandle(handleId, errstr) ? 1 : 0;
}

int auxlab2StartCallback(void* owner, uint64_t id, AuxObj obj, const auxPlaybackCallbackSpec& spec, std::string& err) {
  return static_cast<MainWindow*>(owner)->startPlaybackHandle(id, obj, 1, false, err, &spec);
}

int auxlab2StartDevicePlayback(void* owner, uint64_t id, AuxObj obj, int repeat, int deviceId, std::string& err) {
  return static_cast<MainWindow*>(owner)->startPlaybackHandle(id, obj, repeat, false, err, nullptr, deviceId);
}

int auxlab2StartPlayback(void* userdata,
                         std::uint64_t handleId,
                         AuxObj obj,
                         int repeatCount,
                         int reuseExistingHandle,
                         std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 playback backend has no MainWindow owner.";
    return 0;
  }
  return window->startPlaybackHandle(handleId, obj, repeatCount, reuseExistingHandle != 0, errstr) ? 1 : 0;
}

int auxlab2ControlPlayback(void* userdata,
                           std::uint64_t handleId,
                           auxPlaybackCommand command,
                           std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 playback backend has no MainWindow owner.";
    return 0;
  }
  return window->controlPlaybackHandle(handleId, command, errstr) ? 1 : 0;
}

int auxlab2RecordAudio(void* userdata,
                       int deviceId,
                       int sampleRate,
                       int channelCount,
                       double durationMs,
                       auxRecordResult& result,
                       std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 recording backend has no MainWindow owner.";
    return 0;
  }
  return window->recordAudio(deviceId, sampleRate, channelCount, durationMs, result, errstr) ? 1 : 0;
}

int auxlab2StartAsyncRecord(void* userdata,
                            std::uint64_t handleId,
                            const auxAsyncRecordSpec& spec,
                            std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 async recording backend has no MainWindow owner.";
    return 0;
  }
  return window->startAsyncRecordHandle(handleId, spec, errstr) ? 1 : 0;
}

int auxlab2ControlAsyncRecord(void* userdata,
                              std::uint64_t handleId,
                              auxRecordCommand command,
                              std::string& errstr) {
  auto* window = static_cast<MainWindow*>(userdata);
  if (!window) {
    errstr = "auxlab2 async recording backend has no MainWindow owner.";
    return 0;
  }
  return window->controlAsyncRecordHandle(handleId, command, errstr) ? 1 : 0;
}
}  // namespace

MainWindow::MainWindow() : backendDispatcher_(std::make_unique<WindowBackendDispatcher>(this)) {
  if (!engine_.init()) {
    QMessageBox::critical(nullptr, "AUX", "Failed to initialize AUX engine.");
  } else {
    auxGraphicsBackend backend;
    backend.userdata = backendDispatcher_.get();
    backend.notify = &WindowBackendHook<auxlab2GraphicsNotify>::call;
    backend.current_figure = &WindowBackendHook<auxlab2CurrentFigureId>::call;
    backend.current_axes = &WindowBackendHook<auxlab2CurrentAxesId>::call;
    backend.create_figure = &WindowBackendHook<auxlab2CreateFigure>::call;
    backend.figure_from_handle = &WindowBackendHook<auxlab2FigureFromHandle>::call;
    backend.figure_at_pos = &WindowBackendHook<auxlab2FigureAtPos>::call;
    backend.named_figure = &WindowBackendHook<auxlab2NamedFigure>::call;
    backend.plot = &WindowBackendHook<auxlab2Plot>::call;
    backend.line = &WindowBackendHook<auxlab2Line>::call;
    backend.create_axes = &WindowBackendHook<auxlab2CreateAxes>::call;
    backend.axes_from_handle = &WindowBackendHook<auxlab2AxesFromHandle>::call;
    backend.axes_at_pos = &WindowBackendHook<auxlab2AxesAtPos>::call;
    backend.delete_handle = &WindowBackendHook<auxlab2DeleteHandle>::call;
    backend.repaint_handle = &WindowBackendHook<auxlab2RepaintHandle>::call;
    std::string err;
    if (!engine_.installGraphicsBackend(backend, err)) {
      QMessageBox::warning(this, "AUX Graphics", QString::fromStdString(err));
    }

    auxPlaybackBackend playbackBackend;
    playbackBackend.userdata = backendDispatcher_.get();
    playbackBackend.start = &WindowBackendHook<auxlab2StartPlayback>::call;
    playbackBackend.control = &WindowBackendHook<auxlab2ControlPlayback>::call;
    playbackBackend.record = &WindowBackendHook<auxlab2RecordAudio>::call;
    playbackBackend.record_async_start = &WindowBackendHook<auxlab2StartAsyncRecord>::call;
    playbackBackend.record_async_control = &WindowBackendHook<auxlab2ControlAsyncRecord>::call;
    if (!engine_.installPlaybackBackend(playbackBackend, &WindowBackendHook<auxlab2StartStream>::call,
                                        &WindowBackendHook<auxlab2StartCallback>::call,
                                        &WindowBackendHook<auxlab2StartDevicePlayback>::call, err)) {
      QMessageBox::warning(this, "AUX Playback", QString::fromStdString(err));
    }
  }

  loadPersistedRuntimeSettings();
  buildUi();
  loadRecentUdfFiles();
  buildMenus();
  connectSignals();
  loadPersistedWindowLayout();
  loadHistory();
  refreshVariables();
  refreshDebugView();
  asyncPollTimer_ = new QTimer(this);
  asyncPollTimer_->setInterval(asyncCapturePollMs_);
  connect(asyncPollTimer_, &QTimer::timeout, this, &MainWindow::onAsyncPollTick);
  asyncPollTimer_->start();
  statusBar()->showMessage(
      QString("%1 v%2 (%3)").arg(AUXLAB2_APP_NAME).arg(AUXLAB2_VERSION).arg(AUXLAB2_GIT_HASH),
      5000);
}

MainWindow::~MainWindow() {
  backendDispatcher_->close();
  // Docked figures are deleted by the QWidget base destructor after our
  // window registry and tab layout are gone.
  for (const auto& entry : scopedWindows_) {
    if (entry.window) {
      entry.window->disconnect(this);
      entry.window->removeEventFilter(this);
    }
  }

  if (shellProcess_ && shellProcess_->state() != QProcess::NotRunning) {
    // Don't leave a running shell command (or its pipeline) behind.
    shellProcess_->disconnect(this);
#ifndef Q_OS_WIN
    if (shellProcess_->processId() > 0) {
      ::kill(-static_cast<pid_t>(shellProcess_->processId()), SIGKILL);
    }
#endif
    shellProcess_->kill();
    shellProcess_->waitForFinished(1000);
  }
  engine_.clearGraphicsBackend();
  engine_.clearPlaybackBackend();
  for (const auto& entry : streamPlayers_) delete entry.second;
  streamPlayers_.clear();
  if (varAudioSink_) {
    varAudioSink_->stop();
  }
  for (auto& entry : playbackSessions_) {
    if (entry.second.sink) {
      entry.second.sink->disconnect(this);
      entry.second.sink->stop();
    }
    if (entry.second.buffer) {
      entry.second.buffer->close();
    }
  }
}

bool MainWindow::handleGraphicsBackendEvent(const auxGraphicsEvent& event, std::string& err) {
  Q_UNUSED(err);
  switch (event.kind) {
    case auxGraphicsEventKind::AUX_GRAPHICS_OBJECT_CREATED:
    case auxGraphicsEventKind::AUX_GRAPHICS_OBJECT_DELETED:
    case auxGraphicsEventKind::AUX_GRAPHICS_PROPERTY_CHANGED:
    case auxGraphicsEventKind::AUX_GRAPHICS_CURRENT_FIGURE_CHANGED:
    case auxGraphicsEventKind::AUX_GRAPHICS_CURRENT_AXES_CHANGED:
    case auxGraphicsEventKind::AUX_GRAPHICS_NAMED_PLOT_SOURCE_UPDATED:
      reconcileScopedWindows();
      return true;
  }
  return true;
}

std::uint64_t MainWindow::currentGraphicsFigureId() const {
  return graphicsManager_.currentFigureId();
}

std::uint64_t MainWindow::currentGraphicsAxesId() const {
  return graphicsManager_.currentAxesId();
}

std::uint64_t MainWindow::createGraphicsFigure(std::string& err) {
  auto* window = createEmptyFigureWindow(graphicsManager_.nextUnnamedFigureTitle());
  if (!window) {
    err = "Failed to create figure window.";
    return 0;
  }
  return window->graphicsModel().figure().common.id;
}

std::uint64_t MainWindow::createGraphicsFigureFromHandle(std::uint64_t handleId, std::string& err) {
  if (handleId == 0) {
    err = "Error: invalid figure argument: 0";
    return 0;
  }

  auto* figure = graphicsManager_.findFigureById(handleId);
  if (!figure) {
    err = "Error: figure handle not found: " + std::to_string(handleId);
    return 0;
  }

  focusWindow(figure);
  graphicsManager_.markFocused(figure);
  return figure->graphicsModel().figure().common.id;
}

std::uint64_t MainWindow::createGraphicsFigureAtPos(const std::array<double, 4>& pos, std::string& err) {
  auto* window = createEmptyFigureWindow(graphicsManager_.nextUnnamedFigureTitle(), matlabFigureRectToQt(pos));
  if (!window) {
    err = "Failed to create figure window.";
    return 0;
  }
  return window->graphicsModel().figure().common.id;
}

std::uint64_t MainWindow::createGraphicsNamedFigure(const std::string& sourcePath, std::string& err) {
  const QString path = QString::fromStdString(sourcePath);
  if (path.isEmpty() || !variableSupportsSignalDisplay(path)) {
    err = "Error: variable not plottable: " + sourcePath;
    return 0;
  }

  if (auto* existingScoped = findSignalGraphWindow(path, engine_.activeContext())) {
    focusWindow(existingScoped);
    graphicsManager_.markFocused(existingScoped);
    return existingScoped->graphicsModel().figure().common.id;
  }

  if (auto* existing = graphicsManager_.findNamedFigure(path)) {
    focusWindow(existing);
    graphicsManager_.markFocused(existing);
    return existing->graphicsModel().figure().common.id;
  }

  err.clear();
  return 0;
}

std::uint64_t MainWindow::createGraphicsPlot(std::uint64_t targetHandleId,
                                             AuxObj obj,
                                             const std::string& sourceExpr,
                                             const std::string& styleText,
                                             std::string& err) {
  auto sig = buildSignalDataFromAuxObj(obj, engine_.runtimeSettings().sampleRate);
  if (!sig) {
    err = "Error: plot argument is not plottable.";
    return 0;
  }

  SignalGraphWindow* targetWindow = nullptr;
  if (targetHandleId != 0) {
    targetWindow = graphicsManager_.findFigureById(targetHandleId);
    if (!targetWindow) {
      if (auto* owner = graphicsManager_.findAxesOwner(targetHandleId)) {
        owner->selectAxes(targetHandleId);
        targetWindow = owner;
      }
    }
    if (!targetWindow) {
      err = "Error: figure/axes handle not found: " + std::to_string(targetHandleId);
      return 0;
    }
  }

  if (!targetWindow) {
    targetWindow = createSignalFigureWindow(
        graphicsManager_.nextUnnamedFigureTitle(), graphSignalDataForDisplay(sig), false, QString(), false);
  } else {
    targetWindow->updateData(graphSignalDataForDisplay(sig));
    focusWindow(targetWindow);
    graphicsManager_.markFocused(targetWindow);
  }

  const QString expr = QString::fromStdString(sourceExpr);
  if (!expr.isEmpty() && !sig->isAudio && !sig->channels.empty()) {
    const int expectedLength = static_cast<int>(sig->channels.front().samples.size());
    if (const auto xdata = extractRangeXData(expr, expectedLength); xdata.has_value()) {
      targetWindow->applyXDataToAllLines(*xdata);
    }
  }

  const QString styleArg = QString::fromStdString(styleText);
  if (!styleArg.isEmpty()) {
    const PlotStyleSpec styleSpec = parsePlotStyleString(styleArg);
    if (!styleSpec.valid) {
      err = "Error: invalid plot style: \"" + styleText + "\"";
      return 0;
    }
    targetWindow->applyStyleToAllLines(styleSpec.hasColor ? std::optional<QColor>(styleSpec.color) : std::nullopt,
                                       styleSpec.marker,
                                       styleSpec.lineStyle);
  }

  const auto figure = targetWindow->graphicsModel().figure().common.id;
  progressivePlots_.erase(figure);
  if (auto source = aux_progressive_audio(obj))
    progressivePlots_[figure] = {targetWindow, source, sig->channels.front().samples.size()};
  return targetWindow ? targetWindow->graphicsModel().figure().common.id : 0;
}

std::uint64_t MainWindow::createGraphicsLine(std::uint64_t targetHandleId,
                                             AuxObj xObj,
                                             AuxObj yObj,
                                             std::string& err) {
  QVector<double> xVals;
  QVector<double> yVals;

  if (yObj == nullptr) {
    auto maybeY = numericVectorFromAuxObj(xObj);
    if (!maybeY.has_value()) {
      err = "Error: line data is not a numeric vector.";
      return 0;
    }
    yVals = *maybeY;
    xVals.reserve(yVals.size());
    for (int i = 0; i < yVals.size(); ++i) {
      xVals.push_back(i + 1);
    }
  } else {
    auto maybeX = numericVectorFromAuxObj(xObj);
    auto maybeY = numericVectorFromAuxObj(yObj);
    if (!maybeX.has_value()) {
      err = "Error: line x data is not a numeric vector.";
      return 0;
    }
    if (!maybeY.has_value()) {
      err = "Error: line data is not a numeric vector.";
      return 0;
    }
    xVals = *maybeX;
    yVals = *maybeY;
    if (xVals.size() != yVals.size()) {
      err = "Error: x and y for line() must have the same length.";
      return 0;
    }
  }

  SignalGraphWindow* targetWindow = nullptr;
  std::uint64_t targetAxesId = 0;
  if (targetHandleId != 0) {
    if (auto* owner = graphicsManager_.findAxesOwner(targetHandleId)) {
      owner->selectAxes(targetHandleId);
      targetWindow = owner;
      targetAxesId = targetHandleId;
    } else if (auto* figure = graphicsManager_.findFigureById(targetHandleId)) {
      targetWindow = figure;
      if (const auto* currentAxes = figure->graphicsModel().currentAxes()) {
        targetAxesId = currentAxes->common.id;
      } else {
        targetAxesId = figure->addAxes({0.08, 0.18, 0.86, 0.72});
      }
    } else {
      err = "Error: figure/axes handle not found: " + std::to_string(targetHandleId);
      return 0;
    }
  }

  if (!targetWindow) {
    const auto emptyData = std::make_shared<const SignalData>();
    targetWindow = createSignalFigureWindow(graphicsManager_.nextUnnamedFigureTitle(), emptyData, false, QString(), false);
    if (!targetWindow) {
      err = "Failed to create figure window for line().";
      return 0;
    }
    if (const auto* currentAxes = targetWindow->graphicsModel().currentAxes()) {
      targetAxesId = currentAxes->common.id;
    } else {
      targetAxesId = targetWindow->addAxes({0.08, 0.18, 0.86, 0.72});
    }
  }

  const auto lineId = targetWindow->addLine(targetAxesId, xVals, yVals);
  if (lineId == 0) {
    err = "Error: failed to create line object.";
    return 0;
  }
  focusWindow(targetWindow);
  graphicsManager_.markFocused(targetWindow);
  return lineId;
}

std::uint64_t MainWindow::createGraphicsAxes(std::string& err) {
  SignalGraphWindow* window = graphicsManager_.currentFigureWindow();
  if (!window) {
    window = createEmptyFigureWindow(graphicsManager_.nextUnnamedFigureTitle());
  }
  if (!window) {
    err = "Failed to create figure window for axes().";
    return 0;
  }
  const auto axesId = window->addAxes({0.08, 0.18, 0.86, 0.72});
  if (axesId == 0) {
    err = "Failed to create axes.";
    return 0;
  }
  window->selectAxes(axesId);
  focusWindow(window);
  graphicsManager_.markFocused(window);
  return axesId;
}

std::uint64_t MainWindow::createGraphicsAxesFromHandle(std::uint64_t handleId, std::string& err) {
  if (handleId == 0) {
    err = "Error: invalid axes argument: 0";
    return 0;
  }

  if (auto* owner = graphWindowForHandle(handleId)) {
    const QString type = graphicsHandleProperty(handleId, QStringLiteral("type")).trimmed();
    if (isQuotedStringLiteral(type) && unquoteStringLiteral(type) == QStringLiteral("axes")) {
      owner->selectAxes(handleId);
      graphicsManager_.markFocused(owner);
      focusWindow(owner);
      return handleId;
    }

    if (owner->graphicsModel().figure().common.id == handleId) {
      const auto axesId = owner->addAxes({0.08, 0.18, 0.86, 0.72});
      if (axesId == 0) {
        err = "Failed to create axes.";
        return 0;
      }
      owner->selectAxes(axesId);
      graphicsManager_.markFocused(owner);
      focusWindow(owner);
      return axesId;
    }
  }

  if (auto* figure = graphicsManager_.findFigureById(handleId)) {
    const auto axesId = figure->addAxes({0.08, 0.18, 0.86, 0.72});
    if (axesId == 0) {
      err = "Failed to create axes.";
      return 0;
    }
    figure->selectAxes(axesId);
    graphicsManager_.markFocused(figure);
    focusWindow(figure);
    return axesId;
  }

  err = "Error: figure/axes handle not found: " + std::to_string(handleId);
  return 0;
}

std::uint64_t MainWindow::createGraphicsAxesAtPos(const std::array<double, 4>& pos, std::string& err) {
  SignalGraphWindow* window = graphicsManager_.currentFigureWindow();
  if (!window) {
    window = createEmptyFigureWindow(graphicsManager_.nextUnnamedFigureTitle());
  }
  if (!window) {
    err = "Failed to create figure window for axes().";
    return 0;
  }
  const auto axesId = window->addAxes(pos);
  if (axesId == 0) {
    err = "Failed to create axes.";
    return 0;
  }
  window->selectAxes(axesId);
  graphicsManager_.markFocused(window);
  focusWindow(window);
  return axesId;
}

bool MainWindow::deleteGraphicsHandle(std::uint64_t handleId, std::string& err) {
  if (handleId == 0) {
    err = "Error: delete() requires a graphics handle.";
    return false;
  }

  if (auto* figure = graphicsManager_.findFigureById(handleId)) {
    const bool deletingCurrent = (graphicsManager_.currentFigureWindow() == figure);
    if (deletingCurrent) {
      graphicsManager_.clearCurrentWindow(figure);
    }
    figure->close();
    return true;
  }

  if (auto* owner = graphicsManager_.findAxesOwner(handleId)) {
    const bool deletingCurrentAxes = (graphicsManager_.currentFigureWindow() == owner &&
                                      graphicsManager_.currentAxesId() == handleId);
    if (!owner->removeAxes(handleId)) {
      err = "Error: graphics handle not found: " + std::to_string(handleId);
      return false;
    }
    if (deletingCurrentAxes) {
      graphicsManager_.markFocused(owner);
    }
    return true;
  }

  for (auto it = scopedWindows_.rbegin(); it != scopedWindows_.rend(); ++it) {
    if (it->kind != WindowKind::Graph || !it->window) {
      continue;
    }
    if (auto* g = qobject_cast<SignalGraphWindow*>(it->window.data())) {
      if (g->graphicsModel().containsLine(handleId)) {
        if (!g->removeLine(handleId)) {
          err = "Error: graphics handle not found: " + std::to_string(handleId);
          return false;
        }
        return true;
      }
      if (g->graphicsModel().containsText(handleId)) {
        if (!g->removeText(handleId)) {
          err = "Error: graphics handle not found: " + std::to_string(handleId);
          return false;
        }
        return true;
      }
    }
  }

  err = "Error: graphics handle not found: " + std::to_string(handleId);
  return false;
}

bool MainWindow::repaintGraphicsHandle(std::uint64_t handleId, std::string& err) {
  if (handleId == 0) {
    err = "Error: repaint() requires a graphics handle.";
    return false;
  }

  SignalGraphWindow* owner = graphWindowForHandle(handleId);
  if (!owner) {
    err = "Error: graphics handle not found: " + std::to_string(handleId);
    return false;
  }

  if (!owner->isVisible()) {
    owner->show();
  }
  owner->refreshGraphics();
  owner->repaint();
  return true;
}

void MainWindow::buildUi() {
  setWindowTitle(QString("%1 v%2").arg(AUXLAB2_APP_NAME).arg(AUXLAB2_VERSION));
  resize(1200, 760);

  auto* central = new QWidget(this);
  auto* layout = new QVBoxLayout(central);

  auto* splitter = new QSplitter(this);
  mainSplitter_ = splitter;

  auto* commandAndFigureSplitter = new QSplitter(Qt::Vertical, this);
  commandAndFigureSplitter->setChildrenCollapsible(false);

  commandBox_ = new CommandConsole(this);

  figureTabs_ = new QTabWidget(commandAndFigureSplitter);
  figureTabs_->setDocumentMode(true);
  figureTabs_->setMovable(true);
  figureTabs_->setTabsClosable(false);
  figureTabs_->setMinimumHeight(180);

  detachFigureButton_ = new QToolButton(figureTabs_);
  detachFigureButton_->setText(QStringLiteral("Detach"));
  detachFigureButton_->setToolTip(QStringLiteral("Move the current figure to an independent window"));
  detachFigureButton_->setEnabled(false);
  figureTabs_->setCornerWidget(detachFigureButton_, Qt::TopRightCorner);
  // Clicking the already-selected tab opens the figure menu (see eventFilter).
  figureTabs_->tabBar()->installEventFilter(this);

  commandAndFigureSplitter->addWidget(commandBox_);
  commandAndFigureSplitter->addWidget(figureTabs_);
  commandAndFigureSplitter->setStretchFactor(0, 2);
  commandAndFigureSplitter->setStretchFactor(1, 3);
  commandAndFigureSplitter->setSizes({280, 420});

  auto* variablePanel = new QWidget(this);
  auto* variableLayout = new QVBoxLayout(variablePanel);
  variableLayout->setContentsMargins(0, 0, 0, 0);

  auto* variableSectionSplitter = new QSplitter(Qt::Vertical, variablePanel);
  variableSectionSplitter_ = variableSectionSplitter;

  auto* audioSection = new QWidget(variableSectionSplitter);
  auto* audioLayout = new QVBoxLayout(audioSection);
  audioLayout->setContentsMargins(0, 0, 0, 0);
  audioLayout->addWidget(new QLabel("Audio Objects", audioSection));
  audioVariableBox_ = new QTreeWidget(audioSection);
  audioVariableBox_->setColumnCount(AudioColumnCount);
  audioVariableBox_->setHeaderLabels({"Name", "Chan", "dBRMS", "Size", "Signal Intervals", "Durations"});
  audioVariableBox_->header()->setSectionResizeMode(QHeaderView::Interactive);
  audioVariableBox_->header()->setStretchLastSection(false);
  audioVariableBox_->setColumnWidth(AudioColumnName, 180);
  audioVariableBox_->setColumnWidth(AudioColumnChannels, 45);
  audioVariableBox_->setColumnWidth(AudioColumnRms, 140);
  audioVariableBox_->setColumnWidth(AudioColumnSize, 120);
  audioVariableBox_->setColumnWidth(AudioColumnIntervals, 360);
  audioVariableBox_->setColumnWidth(AudioColumnDurations, 180);
  applyAudioColumnVisibility();
  audioVariableBox_->setSelectionMode(QAbstractItemView::ExtendedSelection);
  audioVariableBox_->setContextMenuPolicy(Qt::CustomContextMenu);
  audioVariableBox_->installEventFilter(this);
  audioLayout->addWidget(audioVariableBox_);

  auto* nonAudioSection = new QWidget(variableSectionSplitter);
  auto* nonAudioLayout = new QVBoxLayout(nonAudioSection);
  nonAudioLayout->setContentsMargins(0, 0, 0, 0);
  nonAudioLayout->addWidget(new QLabel("Non-Audio Objects", nonAudioSection));
  nonAudioVariableBox_ = new QTreeWidget(nonAudioSection);
  nonAudioVariableBox_->setColumnCount(4);
  nonAudioVariableBox_->setHeaderLabels({"Name", "Type", "Size", "Content"});
  nonAudioVariableBox_->header()->setSectionResizeMode(QHeaderView::Interactive);
  nonAudioVariableBox_->header()->setStretchLastSection(false);
  nonAudioVariableBox_->setColumnWidth(0, 180);
  nonAudioVariableBox_->setColumnWidth(1, 90);
  nonAudioVariableBox_->setColumnWidth(2, 120);
  nonAudioVariableBox_->setColumnWidth(3, 360);
  nonAudioVariableBox_->setSelectionMode(QAbstractItemView::ExtendedSelection);
  nonAudioVariableBox_->setContextMenuPolicy(Qt::CustomContextMenu);
  nonAudioVariableBox_->installEventFilter(this);
  nonAudioLayout->addWidget(nonAudioVariableBox_);

  variableSectionSplitter->addWidget(audioSection);
  variableSectionSplitter->addWidget(nonAudioSection);
  variableSectionSplitter->setStretchFactor(0, 1);
  variableSectionSplitter->setStretchFactor(1, 1);
  variableSectionSplitter->setChildrenCollapsible(false);
  variableLayout->addWidget(variableSectionSplitter);

  historyBox_ = new QListWidget(this);
  historyBox_->setSelectionMode(QAbstractItemView::SingleSelection);
  historyBox_->installEventFilter(this);

  splitter->addWidget(commandAndFigureSplitter);
  splitter->addWidget(variablePanel);
  splitter->addWidget(historyBox_);
  splitter->setStretchFactor(0, 4);
  splitter->setStretchFactor(1, 2);
  splitter->setStretchFactor(2, 2);

  layout->addWidget(splitter);
  setCentralWidget(central);

  debugWindow_ = new UdfDebugWindow(this);
  debugWindow_->hide();
  debugWindow_->installEventFilter(this);

  udfFileWatcher_ = new QFileSystemWatcher(this);
}

void MainWindow::buildMenus() {
  auto* fileMenu = menuBar()->addMenu("&File");
  openUdfFileAction_ = fileMenu->addAction("&Open UDF...");
  openUdfFileAction_->setShortcut(QKeySequence::Open);
  openUdfFileAction_->setShortcutContext(Qt::ApplicationShortcut);
  openRecentMenu_ = fileMenu->addMenu("Open &Recent");
  openRecentMenu_->menuAction()->setShortcut(QKeySequence("Ctrl+Shift+R"));
  openRecentMenu_->menuAction()->setShortcutContext(Qt::ApplicationShortcut);
  updateRecentUdfMenu();
  openRecentQuickAction_ = fileMenu->addAction("Open Most &Recent");
  openRecentQuickAction_->setShortcut(QKeySequence("Ctrl+Shift+O"));
  openRecentQuickAction_->setShortcutContext(Qt::ApplicationShortcut);
  closeUdfFileAction_ = fileMenu->addAction("&Close UDF");
  closeUdfFileAction_->setEnabled(false);
  fileMenu->addSeparator();
  auto* exportHistoryAction = fileMenu->addAction("Export &History as Plain Text...");
  connect(exportHistoryAction, &QAction::triggered, this, &MainWindow::exportHistoryAsPlainText);

  auto* editMenu = menuBar()->addMenu("&Edit");
#ifdef Q_OS_MAC
  undoAction_ = editMenu->addAction("&Undo Object Change");
  undoAction_->setShortcut(QKeySequence(QKeyCombination(Qt::ControlModifier | Qt::ShiftModifier, Qt::Key_Z)));
#else
  undoAction_ = editMenu->addAction("&Undo Object Change");
  undoAction_->setShortcut(QKeySequence::Undo);
#endif
  undoAction_->setShortcutContext(Qt::ApplicationShortcut);

#ifdef Q_OS_MAC
  redoAction_ = editMenu->addAction("&Redo Object Change");
  redoAction_->setShortcut(QKeySequence(QKeyCombination(Qt::ControlModifier, Qt::Key_Y)));
#else
  redoAction_ = editMenu->addAction("&Redo Object Change");
  redoAction_->setShortcut(QKeySequence(QKeyCombination(Qt::ControlModifier, Qt::Key_Y)));
#endif
  redoAction_->setShortcutContext(Qt::ApplicationShortcut);

  auto* viewMenu = menuBar()->addMenu("&View");
  showDebugWindowAction_ = viewMenu->addAction("Show &Debug Window");
  showDebugWindowAction_->setCheckable(true);
  showDebugWindowAction_->setChecked(false);
  showDebugWindowAction_->setShortcut(QKeySequence("Ctrl+Alt+D"));
  showDebugWindowAction_->setShortcutContext(Qt::ApplicationShortcut);
  focusDebugWindowAction_ = viewMenu->addAction("Focus &Debug Window");
  focusDebugWindowAction_->setShortcut(QKeySequence(Qt::Key_F12));
  focusDebugWindowAction_->setShortcutContext(Qt::ApplicationShortcut);
  focusMainWindowAction_ = viewMenu->addAction("Focus &Main Window");
  focusMainWindowAction_->setShortcut(QKeySequence("Shift+F12"));
  focusMainWindowAction_->setShortcutContext(Qt::ApplicationShortcut);

  auto* windowMenu = menuBar()->addMenu("&Window");

  auto* nextWindowAction = windowMenu->addAction("Next Window");
  nextWindowAction->setShortcut(primaryWindowShortcut(Qt::Key_Tab));
  nextWindowAction->setShortcutContext(Qt::ApplicationShortcut);
  connect(nextWindowAction, &QAction::triggered, this, [this]() { focusScopedWindowByOffset(+1); });

  auto* prevWindowAction = windowMenu->addAction("Previous Window");
  prevWindowAction->setShortcut(primaryWindowShortcut(Qt::Key_Tab, Qt::ShiftModifier));
  prevWindowAction->setShortcutContext(Qt::ApplicationShortcut);
  connect(prevWindowAction, &QAction::triggered, this, [this]() { focusScopedWindowByOffset(-1); });

  windowMenu->addSeparator();
  for (int i = 1; i <= 9; ++i) {
    auto* nthAction = windowMenu->addAction(QString("Focus Window %1").arg(i));
    nthAction->setShortcut(primaryWindowShortcut(static_cast<Qt::Key>(Qt::Key_0 + i)));
    nthAction->setShortcutContext(Qt::ApplicationShortcut);
    connect(nthAction, &QAction::triggered, this, [this, i]() { focusScopedWindowByIndex(i); });
  }

  windowMenu->addSeparator();
  auto* nextGraphAction = windowMenu->addAction("Next Graph Window");
  nextGraphAction->setShortcut(primaryWindowShortcut(Qt::Key_G));
  nextGraphAction->setShortcutContext(Qt::ApplicationShortcut);
  connect(nextGraphAction, &QAction::triggered, this, [this]() {
    focusScopedWindowByOffset(+1, WindowKind::Graph);
  });

  auto* prevGraphAction = windowMenu->addAction("Previous Graph Window");
  prevGraphAction->setShortcut(primaryWindowShortcut(Qt::Key_G, Qt::ShiftModifier));
  prevGraphAction->setShortcutContext(Qt::ApplicationShortcut);
  connect(prevGraphAction, &QAction::triggered, this, [this]() {
    focusScopedWindowByOffset(-1, WindowKind::Graph);
  });

  auto* nextTableAction = windowMenu->addAction("Next Table Window");
  nextTableAction->setShortcut(primaryWindowShortcut(Qt::Key_T));
  nextTableAction->setShortcutContext(Qt::ApplicationShortcut);
  connect(nextTableAction, &QAction::triggered, this, [this]() {
    focusScopedWindowByOffset(+1, WindowKind::Table);
  });

  auto* prevTableAction = windowMenu->addAction("Previous Table Window");
  prevTableAction->setShortcut(primaryWindowShortcut(Qt::Key_T, Qt::ShiftModifier));
  prevTableAction->setShortcutContext(Qt::ApplicationShortcut);
  connect(prevTableAction, &QAction::triggered, this, [this]() {
    focusScopedWindowByOffset(-1, WindowKind::Table);
  });

  windowMenu->addSeparator();
  auto* toggleLastTwoAction = windowMenu->addAction("Toggle Last Two Windows");
  toggleLastTwoAction->setShortcut(primaryWindowShortcut(Qt::Key_QuoteLeft));
  toggleLastTwoAction->setShortcutContext(Qt::ApplicationShortcut);
  connect(toggleLastTwoAction, &QAction::triggered, this, &MainWindow::toggleLastTwoScopedWindows);

  auto* closeAllScopedAction = windowMenu->addAction("Close All Windows In Scope");
  closeAllScopedAction->setShortcut(primaryWindowShortcut(Qt::Key_W, Qt::ShiftModifier));
  closeAllScopedAction->setShortcutContext(Qt::ApplicationShortcut);
  connect(closeAllScopedAction, &QAction::triggered, this, &MainWindow::closeAllScopedWindowsInCurrentScope);

  auto* settingsMenu = menuBar()->addMenu("&Settings");
  showSettingsAction_ = settingsMenu->addAction("View Runtime &Settings");

  const auto showAudioDevices = [this](QAudioDevice::Mode mode) {
    const bool input = mode == QAudioDevice::Input;
    QDialog dialog(this);
    dialog.setWindowTitle(input ? "Audio Input Devices" : "Audio Output Devices");
    auto* layout = new QVBoxLayout(&dialog);
    auto* list = new QPlainTextEdit(&dialog);
    list->setReadOnly(true);
    layout->addWidget(list);
    const QString command = input ? QStringLiteral("#audioinputs") : QStringLiteral("#audiooutputs");
    layout->addWidget(new QLabel(QStringLiteral("Run %1 in the console to see current IDs.").arg(command), &dialog));
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QMediaDevices devices;
    const auto refresh = [list, mode]() { list->setPlainText(audioDeviceList(mode)); };
    connect(&devices, input ? &QMediaDevices::audioInputsChanged : &QMediaDevices::audioOutputsChanged,
            list, refresh);
    refresh();
    dialog.resize(500, 280);
    dialog.exec();
  };
  settingsMenu->addAction("Audio &Input Devices...", this, [showAudioDevices]() {
    showAudioDevices(QAudioDevice::Input);
  });
  settingsMenu->addAction("Audio &Output Devices...", this, [showAudioDevices]() {
    showAudioDevices(QAudioDevice::Output);
  });

  auto* helpMenu = menuBar()->addMenu("&Help");
  showAboutAction_ = helpMenu->addAction("&About auxlab2");

  auto* debugMenu = menuBar()->addMenu("&Debug");
  toggleBreakpointAction_ = debugMenu->addAction("Toggle &Breakpoint");
  toggleBreakpointAction_->setShortcut(QKeySequence(Qt::Key_F9));
  toggleBreakpointAction_->setShortcutContext(Qt::ApplicationShortcut);

  debugContinueAction_ = debugMenu->addAction("&Continue");
  debugContinueAction_->setShortcut(QKeySequence(Qt::Key_F5));
  debugContinueAction_->setShortcutContext(Qt::ApplicationShortcut);

  debugStepOverAction_ = debugMenu->addAction("Step &Over");
  debugStepOverAction_->setShortcut(QKeySequence(Qt::Key_F10));
  debugStepOverAction_->setShortcutContext(Qt::ApplicationShortcut);

  debugStepInAction_ = debugMenu->addAction("Step &In");
  debugStepInAction_->setShortcut(QKeySequence(Qt::Key_F11));
  debugStepInAction_->setShortcutContext(Qt::ApplicationShortcut);

  debugStepOutAction_ = debugMenu->addAction("Step O&ut");
  debugStepOutAction_->setShortcut(QKeySequence("Shift+F11"));
  debugStepOutAction_->setShortcutContext(Qt::ApplicationShortcut);

  debugAbortAction_ = debugMenu->addAction("&Abort");
  debugAbortAction_->setShortcut(QKeySequence("Shift+F5"));
  debugAbortAction_->setShortcutContext(Qt::ApplicationShortcut);
}

void MainWindow::connectSignals() {
  connect(commandBox_, &CommandConsole::commandSubmitted, this, [this](const QString& cmd) {
    runCommand(cmd);
  });
  connect(commandBox_, &CommandConsole::interruptRequested, this, &MainWindow::interruptShellProcess);
  connect(commandBox_, &CommandConsole::historyNavigateRequested, this, &MainWindow::navigateHistoryFromCommand);
  connect(commandBox_, &CommandConsole::reverseSearchRequested, this, &MainWindow::reverseSearchFromCommand);
  connect(commandBox_, &CommandConsole::objectUndoRequested, this, &MainWindow::undoObjectCommand);
  connect(commandBox_, &CommandConsole::objectRedoRequested, this, &MainWindow::redoObjectCommand);
  connect(detachFigureButton_, &QToolButton::clicked, this, &MainWindow::detachCurrentGraphTab);
  connect(figureTabs_, &QTabWidget::currentChanged, this, [this](int index) {
    updateFigureTabControls();
    auto* graph = qobject_cast<SignalGraphWindow*>(figureTabs_->widget(index));
    if (graph) {
      graphicsManager_.markFocused(graph);
      noteScopedWindowFocus(graph);
      graph->setFocus(Qt::OtherFocusReason);
    }
  });
  connect(audioVariableBox_, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
    showVariableContextMenu(audioVariableBox_, pos);
  });
  connect(nonAudioVariableBox_, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
    showVariableContextMenu(nonAudioVariableBox_, pos);
  });

  connect(openUdfFileAction_, &QAction::triggered, this, &MainWindow::openUdfFile);
  connect(openRecentQuickAction_, &QAction::triggered, this, [this]() {
    if (recentUdfFiles_.isEmpty()) {
      statusBar()->showMessage("No recent UDF files.", 2000);
      return;
    }
    const QString target = recentUdfFiles_.front();
    if (!QFileInfo::exists(target)) {
      recentUdfFiles_.removeFirst();
      updateRecentUdfMenu();
      statusBar()->showMessage("Most recent UDF file no longer exists.", 2500);
      return;
    }

    std::string err;
    if (!engine_.loadUdfFile(target.toStdString(), err)) {
      QMessageBox::warning(this, "Open Most Recent UDF", QString::fromStdString(err));
      return;
    }

    QFileInfo fi(target);
    currentUdfFilePath_ = fi.absoluteFilePath();
    currentUdfName_ = fi.completeBaseName();
    closeUdfFileAction_->setEnabled(true);

    debugWindow_->setFile(currentUdfFilePath_);
    const auto bps = engine_.getBreakpoints(currentUdfName_.toStdString());
    QSet<int> qbps;
    for (int line : bps) {
      qbps.insert(line);
    }
    debugWindow_->setBreakpoints(qbps);
    addRecentUdfFile(currentUdfFilePath_);
    startWatchingCurrentUdf();
    toggleDebugWindowVisible(true);
    refreshDebugView();
  });
  connect(closeUdfFileAction_, &QAction::triggered, this, &MainWindow::closeUdfFile);
  connect(showDebugWindowAction_, &QAction::toggled, this, &MainWindow::toggleDebugWindowVisible);
  connect(focusMainWindowAction_, &QAction::triggered, this, &MainWindow::focusMainWindow);
  connect(focusDebugWindowAction_, &QAction::triggered, this, &MainWindow::focusDebugWindow);
  connect(showSettingsAction_, &QAction::triggered, this, &MainWindow::showSettingsDialog);
  connect(showAboutAction_, &QAction::triggered, this, &MainWindow::showAboutDialog);
  connect(undoAction_, &QAction::triggered, this, &MainWindow::undoObjectCommand);
  connect(redoAction_, &QAction::triggered, this, &MainWindow::redoObjectCommand);
  connect(toggleBreakpointAction_, &QAction::triggered, this, &MainWindow::toggleBreakpointAtCursor);
  connect(debugContinueAction_, &QAction::triggered, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_CONTINUE);
  });
  connect(debugStepOverAction_, &QAction::triggered, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_STEP);
  });
  connect(debugStepInAction_, &QAction::triggered, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_STEP_IN);
  });
  connect(debugStepOutAction_, &QAction::triggered, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_STEP_OUT);
  });
  connect(debugAbortAction_, &QAction::triggered, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_ABORT_BASE);
  });

  connect(historyBox_, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
    if (!item) {
      return;
    }
    const QString cmd = historyItemCommand(item);
    if (cmd.isEmpty()) {
      return;
    }
    injectCommandFromHistory(cmd, true);
  });

  auto variableDoubleClick = [this](QTreeWidgetItem* item, int) {
    if (!item) {
      return;
    }
    if (auto* box = item->treeWidget()) {
      box->setCurrentItem(item);
    }
    openPathDetailDeferred(item->text(0));
  };
  connect(audioVariableBox_, &QTreeWidget::itemDoubleClicked, this, variableDoubleClick);
  connect(nonAudioVariableBox_, &QTreeWidget::itemDoubleClicked, this, variableDoubleClick);

  connect(debugWindow_, &UdfDebugWindow::debugStepOver, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_STEP);
  });
  connect(debugWindow_, &UdfDebugWindow::debugStepIn, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_STEP_IN);
  });
  connect(debugWindow_, &UdfDebugWindow::debugStepOut, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_STEP_OUT);
  });
  connect(debugWindow_, &UdfDebugWindow::debugContinue, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_CONTINUE);
  });
  connect(debugWindow_, &UdfDebugWindow::debugAbort, this, [this]() {
    handleDebugAction(auxDebugAction::AUX_DEBUG_ABORT_BASE);
  });
  connect(debugWindow_, &UdfDebugWindow::breakpointToggleRequested, this, &MainWindow::setBreakpointAtLine);
  connect(udfFileWatcher_, &QFileSystemWatcher::fileChanged, this, [this](const QString& path) {
    if (!QFileInfo::exists(path)) {
      return;
    }
    if (!udfFileWatcher_->files().contains(path)) {
      udfFileWatcher_->addPath(path);
    }
    reloadCurrentUdfIfStale("File changed on disk", true);
  });
}

void MainWindow::closeEvent(QCloseEvent* event) {
  closeAllScopedWindows();
  if (debugWindow_) {
    debugWindow_->close();
  }
  saveHistory();
  saveRecentUdfFiles();
  savePersistedWindowLayout();
  savePersistedRuntimeSettings();
  QMainWindow::closeEvent(event);
}

bool MainWindow::eventFilter(QObject* watched, QEvent* event) {
  if (event->type() == QEvent::WindowActivate || event->type() == QEvent::FocusIn) {
    if (auto* w = qobject_cast<QWidget*>(watched)) {
      noteScopedWindowFocus(w);
    }
  }

  if (watched == debugWindow_) {
    if (event->type() == QEvent::Hide && showDebugWindowAction_) {
      showDebugWindowAction_->setChecked(false);
    } else if (event->type() == QEvent::Show && showDebugWindowAction_) {
      showDebugWindowAction_->setChecked(true);
    }
  }

  if (figureTabs_ && watched == figureTabs_->tabBar()) {
    QTabBar* bar = figureTabs_->tabBar();
    if (event->type() == QEvent::MouseButtonPress) {
      // Record before QTabBar switches tabs, so a click that merely selects a
      // tab does not also open the menu.
      const auto* me = static_cast<QMouseEvent*>(event);
      figureTabPressPos_ = me->position().toPoint();
      figureTabPressIndex_ = me->button() == Qt::LeftButton ? bar->tabAt(figureTabPressPos_) : -1;
      figureTabPressWasCurrent_ = figureTabPressIndex_ >= 0 && figureTabPressIndex_ == figureTabs_->currentIndex();
    } else if (event->type() == QEvent::MouseButtonRelease) {
      const auto* me = static_cast<QMouseEvent*>(event);
      const QPoint releasePos = me->position().toPoint();
      const int index = figureTabPressIndex_;
      const bool isClick = me->button() == Qt::LeftButton && index >= 0 && figureTabPressWasCurrent_ &&
                           bar->tabAt(releasePos) == index &&
                           (releasePos - figureTabPressPos_).manhattanLength() < QApplication::startDragDistance();
      figureTabPressIndex_ = -1;
      figureTabPressWasCurrent_ = false;
      if (isClick) {
        // Defer so QTabBar finishes its own release handling first.
        QTimer::singleShot(0, this, [this, index]() { showFigureTabMenu(index); });
      }
    }
  }

  if (watched == historyBox_ && event->type() == QEvent::KeyPress) {
    auto* ke = static_cast<QKeyEvent*>(event);
    if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
      auto* item = historyBox_->currentItem();
      if (item) {
        const QString cmd = historyItemCommand(item);
        if (!cmd.isEmpty()) {
          injectCommandFromHistory(cmd, false);
        }
      }
      return true;
    }
  }

  if ((watched == audioVariableBox_ || watched == nonAudioVariableBox_) && event->type() == QEvent::KeyPress) {
    auto* ke = static_cast<QKeyEvent*>(event);
    auto* box = qobject_cast<QTreeWidget*>(watched);
    const bool deleteShortcut =
#ifdef Q_OS_MAC
        (ke->modifiers() & Qt::MetaModifier) &&
        (ke->key() == Qt::Key_Backspace || ke->key() == Qt::Key_Delete);
#else
        ke->key() == Qt::Key_Delete && ke->modifiers() == Qt::NoModifier;
#endif
    if (deleteShortcut && box) {
      deleteVariablesFromBox(box);
      return true;
    }
    if (ke->key() == Qt::Key_Return || ke->key() == Qt::Key_Enter) {
      if (watched == audioVariableBox_) {
        focusSignalGraphForSelected();
      } else if (watched == nonAudioVariableBox_) {
        auto* item = nonAudioVariableBox_->currentItem();
        const QString typeTag = item ? item->text(1) : QString();
        if (item && (typeTag == "TEXT" || typeTag == "HNDL" || typeTag == "BIN")) {
          openPathDetailDeferred(item->text(0));
        } else if (item && (typeTag == "VECT" || typeTag.endsWith("-C"))) {
          focusSignalGraphForSelected();
        }
      }
      return true;
    }
    if (ke->key() == Qt::Key_Space) {
      playSelectedAudioFromVarBox();
      return true;
    }
  }

  return QMainWindow::eventFilter(watched, event);
}

void MainWindow::toggleDebugWindowVisible(bool visible) {
  if (!debugWindow_) {
    return;
  }
  if (visible) {
    if (!appliedInitialDebugWindowRect_ && pendingDebugWindowRectValid_ && pendingDebugWindowRect_.isValid()) {
      debugWindow_->setGeometry(pendingDebugWindowRect_);
      appliedInitialDebugWindowRect_ = true;
    }
    debugWindow_->show();
    debugWindow_->raise();
    debugWindow_->activateWindow();
  } else {
    debugWindow_->hide();
  }
}

void MainWindow::focusMainWindow() {
  show();
  raise();
  activateWindow();
}

void MainWindow::focusDebugWindow() {
  toggleDebugWindowVisible(true);
}

void MainWindow::loadRecentUdfFiles() {
  QSettings settings("auxlab2", "auxlab2");
  recentUdfFiles_ = settings.value("recent_udf_files").toStringList();
  while (recentUdfFiles_.size() > kMaxRecentUdfFiles) {
    recentUdfFiles_.removeLast();
  }
}

void MainWindow::saveRecentUdfFiles() const {
  QSettings settings("auxlab2", "auxlab2");
  settings.setValue("recent_udf_files", recentUdfFiles_);
}

void MainWindow::loadPersistedRuntimeSettings() {
  QSettings settings("auxlab2", "auxlab2");
  asyncCapturePollMs_ = std::clamp(settings.value("runtime_settings/async_capture_poll_ms",
                                                  kDefaultAsyncCapturePollMs)
                                       .toInt(),
                                   kMinAsyncCapturePollMs,
                                   kMaxAsyncCapturePollMs);
  audioColumnVisible_[AudioColumnName] = settings.value("runtime_settings/audio_columns/name", true).toBool();
  audioColumnVisible_[AudioColumnChannels] =
      settings.value("runtime_settings/audio_columns/channels", false).toBool();
  audioColumnVisible_[AudioColumnRms] = settings.value("runtime_settings/audio_columns/dbrms", true).toBool();
  audioColumnVisible_[AudioColumnSize] = settings.value("runtime_settings/audio_columns/size", false).toBool();
  audioColumnVisible_[AudioColumnIntervals] =
      settings.value("runtime_settings/audio_columns/intervals", false).toBool();
  audioColumnVisible_[AudioColumnDurations] =
      settings.value("runtime_settings/audio_columns/durations", true).toBool();
  if (!settings.contains("runtime_settings/sample_rate")) {
    return;
  }

  RuntimeSettingsSnapshot cfg = engine_.runtimeSettings();
  cfg.sampleRate = settings.value("runtime_settings/sample_rate", cfg.sampleRate).toInt();
  cfg.displayPrecision = settings.value("runtime_settings/display_precision", cfg.displayPrecision).toInt();
  cfg.displayLimitX = settings.value("runtime_settings/display_limit_x", cfg.displayLimitX).toInt();
  cfg.displayLimitY = settings.value("runtime_settings/display_limit_y", cfg.displayLimitY).toInt();
  cfg.displayLimitBytes = settings.value("runtime_settings/display_limit_bytes", cfg.displayLimitBytes).toInt();
  cfg.displayLimitStr = settings.value("runtime_settings/display_limit_str", cfg.displayLimitStr).toInt();

  cfg.udfPaths.clear();
  const QStringList savedPaths = settings.value("runtime_settings/udf_paths").toStringList();
  for (const QString& p : savedPaths) {
    const QString trimmed = p.trimmed();
    if (!trimmed.isEmpty()) {
      cfg.udfPaths.push_back(trimmed.toStdString());
    }
  }

  std::string err;
  engine_.applyRuntimeSettings(cfg, err);
}

void MainWindow::savePersistedRuntimeSettings() const {
  const RuntimeSettingsSnapshot cfg = engine_.runtimeSettings();
  QSettings settings("auxlab2", "auxlab2");
  settings.setValue("runtime_settings/sample_rate", cfg.sampleRate);
  settings.setValue("runtime_settings/display_precision", cfg.displayPrecision);
  settings.setValue("runtime_settings/display_limit_x", cfg.displayLimitX);
  settings.setValue("runtime_settings/display_limit_y", cfg.displayLimitY);
  settings.setValue("runtime_settings/display_limit_bytes", cfg.displayLimitBytes);
  settings.setValue("runtime_settings/display_limit_str", cfg.displayLimitStr);
  settings.setValue("runtime_settings/async_capture_poll_ms", asyncCapturePollMs_);
  settings.setValue("runtime_settings/audio_columns/name", audioColumnVisible_[AudioColumnName]);
  settings.setValue("runtime_settings/audio_columns/channels", audioColumnVisible_[AudioColumnChannels]);
  settings.setValue("runtime_settings/audio_columns/dbrms", audioColumnVisible_[AudioColumnRms]);
  settings.setValue("runtime_settings/audio_columns/size", audioColumnVisible_[AudioColumnSize]);
  settings.setValue("runtime_settings/audio_columns/intervals", audioColumnVisible_[AudioColumnIntervals]);
  settings.setValue("runtime_settings/audio_columns/durations", audioColumnVisible_[AudioColumnDurations]);

  QStringList paths;
  for (const std::string& p : cfg.udfPaths) {
    paths.push_back(QString::fromStdString(p));
  }
  settings.setValue("runtime_settings/udf_paths", paths);
}

void MainWindow::applyAudioColumnVisibility() {
  if (!audioVariableBox_) {
    return;
  }
  for (int col = 0; col < AudioColumnCount; ++col) {
    audioVariableBox_->setColumnHidden(col, !audioColumnVisible_[col]);
    if (audioColumnVisible_[col] && audioVariableBox_->columnWidth(col) < 40) {
      audioVariableBox_->resizeColumnToContents(col);
      audioVariableBox_->setColumnWidth(col, std::max(60, audioVariableBox_->columnWidth(col)));
    }
  }
}

void MainWindow::loadPersistedWindowLayout() {
  QSettings settings("auxlab2", "auxlab2");

  const QByteArray mainGeometry = settings.value("ui/main_geometry").toByteArray();
  if (!mainGeometry.isEmpty()) {
    restoreGeometry(mainGeometry);
  }

  if (mainSplitter_) {
    const QByteArray splitState = settings.value("ui/main_splitter_state").toByteArray();
    if (!splitState.isEmpty()) {
      mainSplitter_->restoreState(splitState);
    }
  }

  if (variableSectionSplitter_) {
    const QByteArray splitState = settings.value("ui/variable_splitter_state").toByteArray();
    if (!splitState.isEmpty()) {
      variableSectionSplitter_->restoreState(splitState);
    }
  }

  if (audioVariableBox_) {
    // Migrate the old narrow RMS layout once; subsequent manual resizing is
    // still restored normally.
    if (!settings.value("ui/audio_chan_rms_widths_updated", false).toBool()) {
      settings.setValue(QString("ui/audio_column_width_%1").arg(AudioColumnChannels), 45);
      settings.setValue(QString("ui/audio_column_width_%1").arg(AudioColumnRms), 140);
      settings.setValue("ui/audio_chan_rms_widths_updated", true);
    }
    for (int col = 0; col < audioVariableBox_->columnCount(); ++col) {
      const QString key = QString("ui/audio_column_width_%1").arg(col);
      if (settings.contains(key)) {
        audioVariableBox_->setColumnWidth(col, std::max(col == AudioColumnChannels ? 45 : 60, settings.value(key).toInt()));
      }
    }
  }

  if (nonAudioVariableBox_) {
    for (int col = 0; col < nonAudioVariableBox_->columnCount(); ++col) {
      const QString key = QString("ui/non_audio_column_width_%1").arg(col);
      if (settings.contains(key)) {
        nonAudioVariableBox_->setColumnWidth(col, settings.value(key).toInt());
      }
    }
  }

  if (debugWindow_) {
    const QByteArray debugGeometry = settings.value("ui/debug_geometry").toByteArray();
    if (!debugGeometry.isEmpty()) {
      debugWindow_->restoreGeometry(debugGeometry);
    }
    const QRect debugRect = settings.value("ui/debug_rect").toRect();
    pendingDebugWindowRect_ = debugRect;
    pendingDebugWindowRectValid_ = debugRect.isValid();
    appliedInitialDebugWindowRect_ = false;
  }
}

void MainWindow::savePersistedWindowLayout() const {
  QSettings settings("auxlab2", "auxlab2");
  settings.setValue("ui/main_geometry", saveGeometry());
  if (mainSplitter_) {
    settings.setValue("ui/main_splitter_state", mainSplitter_->saveState());
  }
  if (variableSectionSplitter_) {
    settings.setValue("ui/variable_splitter_state", variableSectionSplitter_->saveState());
  }
  if (audioVariableBox_) {
    for (int col = 0; col < audioVariableBox_->columnCount(); ++col) {
      if (!audioVariableBox_->isColumnHidden(col)) {
        settings.setValue(QString("ui/audio_column_width_%1").arg(col), audioVariableBox_->columnWidth(col));
      }
    }
  }
  if (nonAudioVariableBox_) {
    for (int col = 0; col < nonAudioVariableBox_->columnCount(); ++col) {
      settings.setValue(QString("ui/non_audio_column_width_%1").arg(col), nonAudioVariableBox_->columnWidth(col));
    }
  }
  if (debugWindow_) {
    settings.setValue("ui/debug_geometry", debugWindow_->saveGeometry());
    const QRect rect = debugWindow_->normalGeometry().isValid() ? debugWindow_->normalGeometry() : debugWindow_->geometry();
    settings.setValue("ui/debug_rect", rect);
  }
}

void MainWindow::startWatchingCurrentUdf() {
  if (!udfFileWatcher_) {
    return;
  }
  const QStringList watched = udfFileWatcher_->files();
  if (!watched.isEmpty()) {
    udfFileWatcher_->removePaths(watched);
  }
  currentUdfLastModified_ = QDateTime();
  if (currentUdfFilePath_.isEmpty()) {
    return;
  }

  const QFileInfo fi(currentUdfFilePath_);
  if (!fi.exists()) {
    return;
  }

  udfFileWatcher_->addPath(currentUdfFilePath_);
  currentUdfLastModified_ = fi.lastModified();
}

bool MainWindow::reloadCurrentUdfIfStale(const QString& reason, bool forceReload) {
  if (currentUdfFilePath_.isEmpty()) {
    return false;
  }

  const QFileInfo fi(currentUdfFilePath_);
  if (!fi.exists()) {
    return false;
  }

  const QDateTime lastModified = fi.lastModified();
  const bool stale = !currentUdfLastModified_.isValid() || lastModified > currentUdfLastModified_;
  if (!forceReload && !stale) {
    return false;
  }

  std::string err;
  if (!engine_.loadUdfFile(currentUdfFilePath_.toStdString(), err)) {
    statusBar()->showMessage(QString("Failed to reload UDF: %1").arg(QString::fromStdString(err)), 3500);
    return false;
  }

  currentUdfLastModified_ = lastModified;
  const auto bps = engine_.getBreakpoints(currentUdfName_.toStdString());
  QSet<int> qbps;
  for (int line : bps) {
    qbps.insert(line);
  }
  debugWindow_->setBreakpointsForFile(currentUdfFilePath_, qbps);
  statusBar()->showMessage(QString("%1 (%2)").arg(fi.fileName(), reason), 1800);
  return true;
}

void MainWindow::updateRecentUdfMenu() {
  if (!openRecentMenu_) {
    return;
  }

  openRecentMenu_->clear();
  if (recentUdfFiles_.isEmpty()) {
    auto* none = openRecentMenu_->addAction("(No recent files)");
    none->setEnabled(false);
    return;
  }

  for (const QString& path : recentUdfFiles_) {
    QFileInfo fi(path);
    auto* a = openRecentMenu_->addAction(fi.fileName());
    a->setToolTip(path);
    a->setData(path);
    connect(a, &QAction::triggered, this, &MainWindow::openRecentUdf);
  }
}

void MainWindow::addRecentUdfFile(const QString& filePath) {
  recentUdfFiles_.removeAll(filePath);
  recentUdfFiles_.prepend(filePath);
  while (recentUdfFiles_.size() > kMaxRecentUdfFiles) {
    recentUdfFiles_.removeLast();
  }
  updateRecentUdfMenu();
}

void MainWindow::openRecentUdf() {
  auto* action = qobject_cast<QAction*>(sender());
  if (!action) {
    return;
  }
  const QString filePath = action->data().toString();
  if (filePath.isEmpty()) {
    return;
  }
  if (!QFileInfo::exists(filePath)) {
    recentUdfFiles_.removeAll(filePath);
    updateRecentUdfMenu();
    statusBar()->showMessage("Recent file no longer exists.", 2500);
    return;
  }

  std::string err;
  if (!engine_.loadUdfFile(filePath.toStdString(), err)) {
    QMessageBox::warning(this, "Open Recent UDF", QString::fromStdString(err));
    return;
  }

  QFileInfo fi(filePath);
  currentUdfFilePath_ = fi.absoluteFilePath();
  currentUdfName_ = fi.completeBaseName();
  closeUdfFileAction_->setEnabled(true);

  debugWindow_->setFile(currentUdfFilePath_);
  const auto bps = engine_.getBreakpoints(currentUdfName_.toStdString());
  QSet<int> qbps;
  for (int line : bps) {
    qbps.insert(line);
  }
  debugWindow_->setBreakpoints(qbps);
  addRecentUdfFile(currentUdfFilePath_);
  startWatchingCurrentUdf();
  toggleDebugWindowVisible(true);
  refreshDebugView();
}

void MainWindow::openUdfFile() {
  const QString filePath = QFileDialog::getOpenFileName(this, "Open UDF File", QString(), "AUX UDF (*.aux);;All Files (*.*)");
  if (filePath.isEmpty()) {
    return;
  }

  std::string err;
  if (!engine_.loadUdfFile(filePath.toStdString(), err)) {
    QMessageBox::warning(this, "Open UDF", QString::fromStdString(err));
    return;
  }

  QFileInfo fi(filePath);
  currentUdfFilePath_ = fi.absoluteFilePath();
  currentUdfName_ = fi.completeBaseName();
  closeUdfFileAction_->setEnabled(true);

  debugWindow_->setFile(currentUdfFilePath_);
  const auto bps = engine_.getBreakpoints(currentUdfName_.toStdString());
  QSet<int> qbps;
  for (int line : bps) {
    qbps.insert(line);
  }
  debugWindow_->setBreakpoints(qbps);
  addRecentUdfFile(currentUdfFilePath_);
  startWatchingCurrentUdf();
  toggleDebugWindowVisible(true);
  refreshDebugView();
}

void MainWindow::closeUdfFile() {
  if (!currentUdfFilePath_.isEmpty()) {
    debugWindow_->closeFile(currentUdfFilePath_);
  }
  currentUdfFilePath_.clear();
  currentUdfName_.clear();
  debugWindow_->setFile(QString());
  debugWindow_->setBreakpoints(QSet<int>{});
  closeUdfFileAction_->setEnabled(false);
  startWatchingCurrentUdf();
  refreshDebugView();
}

void MainWindow::toggleBreakpointAtCursor() {
  const QString udfName = activeDebugUdfName();
  if (udfName.isEmpty()) {
    statusBar()->showMessage("Open a UDF file first.", 2000);
    return;
  }

  const QString filePath = activeDebugFilePath();
  if (!filePath.isEmpty()) {
    const auto bps = engine_.getBreakpoints(udfName.toStdString());
    QSet<int> qbps;
    for (int line : bps) {
      qbps.insert(line);
    }
    debugWindow_->setBreakpointsForFile(filePath, qbps);
  }
  toggleDebugWindowVisible(true);
  debugWindow_->toggleBreakpointAtCursor();
}

void MainWindow::setBreakpointAtLine(int lineNumber, bool enable) {
  const QString udfName = activeDebugUdfName();
  const QString filePath = activeDebugFilePath();
  if (udfName.isEmpty() || filePath.isEmpty() || lineNumber <= 0) {
    return;
  }

  std::string err;
  if (!engine_.setBreakpoint(udfName.toStdString(), lineNumber, enable, err)) {
    statusBar()->showMessage(QString::fromStdString(err), 2500);
    return;
  }

  const auto bps = engine_.getBreakpoints(udfName.toStdString());
  QSet<int> qbps;
  for (int line : bps) {
    qbps.insert(line);
  }
  debugWindow_->setBreakpointsForFile(filePath, qbps);
  statusBar()->showMessage(enable ? QString("Breakpoint set at line %1").arg(lineNumber)
                                  : QString("Breakpoint cleared at line %1").arg(lineNumber),
                           1500);
}

void MainWindow::runCommand(const QString& cmd, bool addToHistory) {
  if (commandBox_->isBusy()) {
    statusBar()->showMessage(QStringLiteral("A shell command is running; press Ctrl+C to stop it."), 2500);
    return;
  }

  std::vector<CommandSegment> segments;
  QString err;
  const bool hasShell = splitShellSegments(cmd, segments, err);
  if (!err.isEmpty()) {
    if (addToHistory) {
      addHistory(cmd);
    }
    commandBox_->appendExecutionResult(QStringLiteral("Error: %1").arg(err));
    historyNavIndex_ = -1;
    historyDraft_.clear();
    reverseSearchActive_ = false;
    reverseSearchTerm_.clear();
    reverseSearchIndex_ = -1;
    return;
  }
  if (!hasShell) {
    runCommandInternal(cmd, addToHistory, true);
    return;
  }

  if (addToHistory) {
    addHistory(cmd);
  }
  pendingSegments_.assign(segments.begin(), segments.end());
  commandBox_->beginBusy();
  runNextCommandSegment();
}

bool MainWindow::splitShellSegments(const QString& cmd, std::vector<CommandSegment>& segments,
                                    QString& err) const {
  segments.clear();
  err.clear();
  const QStringList lines = cmd.split(QLatin1Char('\n'));
  QStringList auxLines;
  int blockDepth = 0;
  int groupDepth = 0;
  bool hasShell = false;

  auto flushAuxLines = [&]() {
    const QString code = auxLines.join(QLatin1Char('\n'));
    if (!code.trimmed().isEmpty()) {
      segments.push_back({false, code});
    }
    auxLines.clear();
  };

  for (int i = 0; i < lines.size(); ++i) {
    const QString trimmed = lines[i].trimmed();
    if (trimmed.startsWith(QLatin1Char('#'))) {
      if (blockDepth > 0 || groupDepth > 0) {
        err = QStringLiteral("shell (#) line not allowed inside a block (line %1).").arg(i + 1);
        return false;
      }
      flushAuxLines();
      segments.push_back({true, trimmed.mid(1).trimmed()});
      hasShell = true;
      continue;
    }
    auxLines.push_back(lines[i]);
    scanAuxLineNesting(lines[i], blockDepth, groupDepth);
  }
  flushAuxLines();
  return hasShell;
}

void MainWindow::runNextCommandSegment() {
  while (!pendingSegments_.empty()) {
    const CommandSegment segment = pendingSegments_.front();
    pendingSegments_.pop_front();

    if (!segment.isShell) {
      lastEvalFailed_ = false;
      runCommandInternal(segment.text, false, true);
      if (lastEvalFailed_ || engine_.isPaused()) {
        finishCommandSegments();
        return;
      }
      continue;
    }

    if (segment.text.isEmpty()) {
      continue;
    }
    QString output;
    bool ok = true;
    if (runBuiltinShellCommand(segment.text, output, ok)) {
      if (!output.isEmpty()) {
        commandBox_->appendBusyOutput(output + QLatin1Char('\n'));
      }
      if (!ok) {
        finishCommandSegments();
        return;
      }
      continue;
    }

    startShellProcess(segment.text);
    return;  // continues from the process's finished handler
  }
  finishCommandSegments();
}

void MainWindow::finishCommandSegments() {
  if (!pendingSegments_.empty()) {
    const int skipped = static_cast<int>(pendingSegments_.size());
    commandBox_->appendBusyOutput(
        QStringLiteral("(%1 remaining command%2 skipped)\n").arg(skipped).arg(skipped == 1 ? "" : "s"));
    pendingSegments_.clear();
  }
  commandBox_->endBusy();
  updateCommandPrompt();
  historyNavIndex_ = -1;
  historyDraft_.clear();
  reverseSearchActive_ = false;
  reverseSearchTerm_.clear();
  reverseSearchIndex_ = -1;
}

// Handle device queries locally. '#pwd' and '#cd' also run in-process: a child shell's cd would not outlive the child. A cd
// combined with shell operators or variables (e.g. "cd build && make") runs in the shell and
// does not change auxlab2's directory.
bool MainWindow::runBuiltinShellCommand(const QString& shellCmd, QString& output, bool& ok) {
  ok = true;
  if (shellCmd == QStringLiteral("audioinputs")) {
    output = audioDeviceList(QAudioDevice::Input);
    return true;
  }
  if (shellCmd == QStringLiteral("audiooutputs")) {
    output = audioDeviceList(QAudioDevice::Output);
    return true;
  }
  static const QRegularExpression kPwd(R"(^pwd\s*$)");
  static const QRegularExpression kCd(R"(^(?:cd|chdir)(?:\s+(.*))?$)");
  static const QRegularExpression kShellSyntax(R"([;&|<>`$*?])");
  if (kPwd.match(shellCmd).hasMatch()) {
    output = QDir::toNativeSeparators(QDir::currentPath());
    return true;
  }
  const QRegularExpressionMatch cd = kCd.match(shellCmd);
  if (!cd.hasMatch() || kShellSyntax.match(cd.captured(1)).hasMatch()) {
    return false;
  }
  ok = changeWorkingDirectory(cd.captured(1), output);
  return true;
}

bool MainWindow::changeWorkingDirectory(const QString& arg, QString& output) {
  if (engine_.isPaused()) {
    output = QStringLiteral("Error: cd is not available while the debugger is paused.");
    return false;
  }

  QString target = arg.trimmed();
#ifdef Q_OS_WIN
  if (target.startsWith(QStringLiteral("/d "), Qt::CaseInsensitive)) {
    target = target.mid(3).trimmed();
  }
#endif
  if (target.size() >= 2 &&
      ((target.startsWith('"') && target.endsWith('"')) || (target.startsWith('\'') && target.endsWith('\'')))) {
    target = target.mid(1, target.size() - 2);
  }
  if (target.isEmpty() || target == QStringLiteral("~")) {
    target = QDir::homePath();
  } else if (target.startsWith(QStringLiteral("~/"))) {
    target = QDir::homePath() + target.mid(1);
  } else if (target == QStringLiteral("-")) {
    if (previousWorkingDir_.isEmpty()) {
      output = QStringLiteral("Error: cd: no previous directory.");
      return false;
    }
    target = previousWorkingDir_;
  }

  const QString oldDir = QDir::currentPath();
  const QFileInfo info(QDir(oldDir).absoluteFilePath(target));
  if (!info.exists()) {
    output = QStringLiteral("Error: cd: no such directory: %1").arg(target);
    return false;
  }
  if (!info.isDir()) {
    output = QStringLiteral("Error: cd: not a directory: %1").arg(target);
    return false;
  }
  if (!QDir::setCurrent(info.absoluteFilePath())) {
    output = QStringLiteral("Error: cd: cannot change to %1").arg(target);
    return false;
  }
  previousWorkingDir_ = oldDir;
  const QString newDir = QDir::currentPath();
  output = QDir::toNativeSeparators(newDir);

  // Cached UDFs found through the old directory would otherwise keep shadowing the new search.
  // Files open in the UDF editor stay as they are, along with their breakpoints.
  std::vector<std::string> pinned;
  QStringList openFiles = debugWindow_ ? debugWindow_->openFilePaths() : QStringList();
  if (!currentUdfFilePath_.isEmpty()) {
    openFiles.push_back(currentUdfFilePath_);
  }
  for (const QString& file : openFiles) {
    pinned.push_back(QDir::toNativeSeparators(file).toStdString());
  }
  const auto forgotten = engine_.forgetUdfsAfterDirectoryChange(
      QDir::toNativeSeparators(oldDir).toStdString(), QDir::toNativeSeparators(newDir).toStdString(), pinned);
  if (!forgotten.empty()) {
    QStringList names;
    for (const std::string& name : forgotten) {
      names.push_back(QString::fromStdString(name));
    }
    output += QStringLiteral("\n(UDFs to be searched again on next call: %1)").arg(names.join(QStringLiteral(", ")));
  }
  return true;
}

void MainWindow::startShellProcess(const QString& shellCmd) {
  auto* proc = new QProcess(this);
  shellProcess_ = proc;
  shellInterrupted_ = false;
  shellDecoder_ = std::make_unique<QStringDecoder>(QStringDecoder::System);
  proc->setProcessChannelMode(QProcess::MergedChannels);
#ifdef Q_OS_WIN
  proc->setProgram(QStringLiteral("cmd.exe"));
  proc->setNativeArguments(QStringLiteral("/c ") + shellCmd);
#else
  proc->setProgram(QStringLiteral("/bin/sh"));
  proc->setArguments({QStringLiteral("-c"), shellCmd});
  // Own process group, so Ctrl+C reaches every process in a pipeline, not just sh.
  proc->setChildProcessModifier([] { ::setpgid(0, 0); });
#endif

  connect(proc, &QProcess::readyReadStandardOutput, this, [this, proc]() {
    commandBox_->appendBusyOutput((*shellDecoder_)(proc->readAllStandardOutput()));
  });
  connect(proc, &QProcess::errorOccurred, this, [this, proc](QProcess::ProcessError error) {
    if (error != QProcess::FailedToStart || shellProcess_ != proc) {
      return;  // other errors are followed by finished()
    }
    commandBox_->appendBusyOutput(QStringLiteral("Error: could not start the shell: %1\n").arg(proc->errorString()));
    shellProcess_ = nullptr;
    proc->deleteLater();
    finishCommandSegments();
  });
  connect(proc, &QProcess::finished, this, [this, proc](int exitCode, QProcess::ExitStatus status) {
    if (shellProcess_ != proc) {
      return;
    }
    commandBox_->appendBusyOutput((*shellDecoder_)(proc->readAllStandardOutput()));
    const bool ok = !shellInterrupted_ && status == QProcess::NormalExit && exitCode == 0;
    QString note;
    if (shellInterrupted_) {
      note = QStringLiteral("^C (interrupted)");
    } else if (status != QProcess::NormalExit) {
      note = QStringLiteral("(shell command terminated abnormally)");
    } else if (exitCode != 0) {
      note = QStringLiteral("(exit code %1)").arg(exitCode);
    }
    if (!note.isEmpty()) {
      commandBox_->appendAsyncOutput(note);
    }
    shellProcess_ = nullptr;
    proc->deleteLater();
    if (ok) {
      runNextCommandSegment();
    } else {
      finishCommandSegments();
    }
  });

  proc->start();
  proc->closeWriteChannel();  // no console stdin: interactive programs see end of input
}

void MainWindow::interruptShellProcess() {
  if (!shellProcess_ || shellProcess_->state() == QProcess::NotRunning) {
    return;
  }
  const bool alreadyInterrupted = shellInterrupted_;
  shellInterrupted_ = true;
#ifdef Q_OS_WIN
  shellProcess_->kill();
#else
  const pid_t pgid = static_cast<pid_t>(shellProcess_->processId());
  if (pgid <= 0) {
    return;
  }
  // First Ctrl+C sends SIGINT like a terminal; a second one, or a command that ignores SIGINT
  // for 2 s, gets SIGKILL.
  ::kill(-pgid, alreadyInterrupted ? SIGKILL : SIGINT);
  if (!alreadyInterrupted) {
    QPointer<QProcess> guard(shellProcess_);
    QTimer::singleShot(2000, this, [guard, pgid]() {
      if (guard && guard->state() != QProcess::NotRunning) {
        ::kill(-pgid, SIGKILL);
      }
    });
  }
#endif
}

bool MainWindow::isUndoCommand(const QString& cmd) const {
  static const QRegularExpression kUndoPattern(R"(^\s*undo(?:\s*\(\s*\))?\s*;?\s*$)",
                                               QRegularExpression::CaseInsensitiveOption);
  return kUndoPattern.match(cmd).hasMatch();
}

bool MainWindow::isRedoCommand(const QString& cmd) const {
  static const QRegularExpression kRedoPattern(R"(^\s*redo(?:\s*\(\s*\))?\s*;?\s*$)",
                                               QRegularExpression::CaseInsensitiveOption);
  return kRedoPattern.match(cmd).hasMatch();
}

bool MainWindow::shouldCreateObjectUndoCheckpoint(const QString& cmd) const {
  static const QRegularExpression kAssignmentPattern(R"((^|[^=!<>~])=(?!=))");
  static const QRegularExpression kDeleteOrClearPattern(R"(^\s*(delete|clear)\b)",
                                                        QRegularExpression::CaseInsensitiveOption);

  const QStringList parts = splitTopLevelStatements(cmd);
  for (const QString& part : parts) {
    const QString trimmed = part.trimmed();
    if (trimmed.isEmpty() || isUndoCommand(trimmed) || isRedoCommand(trimmed)) {
      continue;
    }
    if (kAsyncAssignment.match(trimmed).hasMatch() || kAssignmentPattern.match(trimmed).hasMatch() ||
        kDeleteOrClearPattern.match(trimmed).hasMatch()) {
      return true;
    }
  }
  return false;
}

bool MainWindow::isReservedUndoVariable(const QString& varName) const {
  return varName.startsWith(QString::fromLatin1(kObjectUndoVarPrefix));
}

QStringList MainWindow::userVariableNames() const {
  QStringList out;
  const auto names = engine_.variableNames();
  out.reserve(static_cast<qsizetype>(names.size()));
  for (const auto& var : names) {
    const QString name = QString::fromStdString(var);
    if (!isReservedUndoVariable(name)) {
      out.push_back(name);
    }
  }
  out.removeDuplicates();
  out.sort(Qt::CaseSensitive);
  return out;
}

MainWindow::ObjectUndoCheckpoint MainWindow::captureObjectUndoCheckpoint(const QString& label, const QString& destination) {
  ObjectUndoCheckpoint checkpoint;
  checkpoint.label = label;
  checkpoint.destination = destination;
  if (destination.isEmpty()) checkpoint.userVars = userVariableNames();
  else if (userVariableNames().contains(destination)) checkpoint.userVars.push_back(destination);
  checkpoint.checkpointVars.reserve(checkpoint.userVars.size());

  const int serial = ++undoCheckpointSerial_;
  for (int i = 0; i < checkpoint.userVars.size(); ++i) {
    const QString hiddenName =
        QString("%1%2_%3").arg(QString::fromLatin1(kObjectUndoVarPrefix)).arg(serial).arg(i);
    if (!engine_.copyVar(checkpoint.userVars[i].toStdString(), hiddenName.toStdString())) {
      checkpoint.label.clear();
      cleanupObjectUndoCheckpoint(checkpoint);
      return {};
    }
    checkpoint.checkpointVars.push_back(hiddenName);
  }

  return checkpoint;
}

void MainWindow::cleanupObjectUndoCheckpoint(const ObjectUndoCheckpoint& checkpoint) {
  for (const QString& hiddenName : checkpoint.checkpointVars) {
    engine_.deleteVar(hiddenName.toStdString());
  }
}

void MainWindow::pruneObjectUndoStack() {
  while (static_cast<int>(undoStack_.size()) > kMaxObjectUndoCheckpoints) {
    cleanupObjectUndoCheckpoint(undoStack_.front());
    undoStack_.erase(undoStack_.begin());
  }
}

void MainWindow::clearRedoObjectUndoStack() {
  for (const auto& checkpoint : redoStack_) {
    cleanupObjectUndoCheckpoint(checkpoint);
  }
  redoStack_.clear();
}

bool MainWindow::restoreObjectUndoCheckpoint(const ObjectUndoCheckpoint& checkpoint, QString& err) {
  if (checkpoint.userVars.size() != checkpoint.checkpointVars.size()) {
    err = QStringLiteral("Undo checkpoint is incomplete.");
    return false;
  }

  const QStringList currentVars = checkpoint.destination.isEmpty() ? userVariableNames() : QStringList{checkpoint.destination};
  for (const QString& name : currentVars) {
    if (!checkpoint.userVars.contains(name)) {
      engine_.deleteVar(name.toStdString());
    }
  }

  for (int i = 0; i < checkpoint.userVars.size(); ++i) {
    if (!engine_.copyVar(checkpoint.checkpointVars[i].toStdString(), checkpoint.userVars[i].toStdString())) {
      err = QString("Failed to restore variable '%1'.").arg(checkpoint.userVars[i]);
      return false;
    }
  }

  err.clear();
  return true;
}

void MainWindow::undoObjectCommand() {
  if (undoStack_.empty()) {
    commandBox_->appendExecutionResult(QStringLiteral("Nothing to undo."));
    return;
  }

  ObjectUndoCheckpoint current = captureObjectUndoCheckpoint(QStringLiteral("redo"), undoStack_.back().destination);
  if (current.label.isEmpty()) {
    commandBox_->appendExecutionResult(QStringLiteral("Error: failed to create redo checkpoint."));
    return;
  }

  ObjectUndoCheckpoint checkpoint = undoStack_.back();
  undoStack_.pop_back();

  QString err;
  if (!restoreObjectUndoCheckpoint(checkpoint, err)) {
    cleanupObjectUndoCheckpoint(current);
    undoStack_.push_back(checkpoint);
    commandBox_->appendExecutionResult(QString("Error: %1").arg(err));
    return;
  }

  current.label = checkpoint.label;
  const QString historyLabel = checkpoint.label;
  redoStack_.push_back(std::move(current));
  cleanupObjectUndoCheckpoint(checkpoint);
  addHistoryComment(QStringLiteral("// undo %1").arg(historyLabel));
  commandBox_->appendExecutionResult(QStringLiteral("Undid object change."));
  refreshVariables();
  refreshDebugView();
  reconcileScopedWindows();
}

void MainWindow::redoObjectCommand() {
  if (redoStack_.empty()) {
    commandBox_->appendExecutionResult(QStringLiteral("Nothing to redo."));
    return;
  }

  ObjectUndoCheckpoint current = captureObjectUndoCheckpoint(QStringLiteral("undo"), redoStack_.back().destination);
  if (current.label.isEmpty()) {
    commandBox_->appendExecutionResult(QStringLiteral("Error: failed to create undo checkpoint."));
    return;
  }

  ObjectUndoCheckpoint checkpoint = redoStack_.back();
  redoStack_.pop_back();

  QString err;
  if (!restoreObjectUndoCheckpoint(checkpoint, err)) {
    cleanupObjectUndoCheckpoint(current);
    redoStack_.push_back(checkpoint);
    commandBox_->appendExecutionResult(QString("Error: %1").arg(err));
    return;
  }

  current.label = checkpoint.label;
  const QString historyLabel = checkpoint.label;
  undoStack_.push_back(std::move(current));
  pruneObjectUndoStack();
  cleanupObjectUndoCheckpoint(checkpoint);
  addHistoryComment(QStringLiteral("// redo %1").arg(historyLabel));
  commandBox_->appendExecutionResult(QStringLiteral("Redid object change."));
  refreshVariables();
  refreshDebugView();
  reconcileScopedWindows();
}

void MainWindow::runCommandInternal(const QString& cmd, bool addToHistory, bool allowUndoCheckpoint) {
  reloadCurrentUdfIfStale("Reloaded after external edit");
  QString actual = translateShorthandLines(cmd);
  lastStartedAsyncRecordHandle_ = 0;
  lastStartedAsyncRecordCallback_.clear();
  // The optional empty-arg group must not be followed by \b: after matching "()" the next
  // position sits between ')' and a non-word char (or end of input), so \b fails, the engine
  // backtracks to the empty alternative and leaves the "()" behind ("x.stop()" -> "stop(x)()").
  // A negative lookahead for an identifier char rejects "x.stopped" the same way \b did while
  // still accepting end of input, ')', ';', etc.
  static const QRegularExpression kMethodPlayEmptyArg(R"(\b([A-Za-z_][A-Za-z0-9_]*)\.play\s*\(\s*\)(?![A-Za-z0-9_]))");
  static const QRegularExpression kMethodPlayNoArg(R"(\b([A-Za-z_][A-Za-z0-9_]*)\.play\b(?!\s*\())");
  static const QRegularExpression kMethodPlayArg(R"(\b([A-Za-z_][A-Za-z0-9_]*)\.play\s*\((.*)\))");
  static const QRegularExpression kMethodStopNoArg(R"(\b([A-Za-z_][A-Za-z0-9_]*)\.stop(?:\s*\(\s*\))?(?![A-Za-z0-9_]))");
  static const QRegularExpression kMethodPauseNoArg(R"(\b([A-Za-z_][A-Za-z0-9_]*)\.pause(?:\s*\(\s*\))?(?![A-Za-z0-9_]))");
  static const QRegularExpression kMethodResumeNoArg(R"(\b([A-Za-z_][A-Za-z0-9_]*)\.resume(?:\s*\(\s*\))?(?![A-Za-z0-9_]))");
  static const QRegularExpression kMethodDeleteNoArg(R"(\b([A-Za-z_][A-Za-z0-9_]*)\.delete(?:\s*\(\s*\))?(?![A-Za-z0-9_]))");
  if (!actual.trimmed().isEmpty()) {
    // Must run before kMethodPlayArg, whose (.*) capture would otherwise turn "x.play()"
    // into "play(x, )".
    actual.replace(kMethodPlayEmptyArg, QStringLiteral("play(\\1)"));
    actual.replace(kMethodPlayArg, QStringLiteral("play(\\1, \\2)"));
    actual.replace(kMethodPlayNoArg, QStringLiteral("play(\\1)"));
    actual.replace(kMethodStopNoArg, QStringLiteral("stop(\\1)"));
    actual.replace(kMethodPauseNoArg, QStringLiteral("pause(\\1)"));
    actual.replace(kMethodResumeNoArg, QStringLiteral("resume(\\1)"));
    actual.replace(kMethodDeleteNoArg, QStringLiteral("delete(\\1)"));
  }
  const QString historyCommand = actual;
  if (isUndoCommand(actual) || isRedoCommand(actual)) {
    if (addToHistory) {
      addHistory(historyCommand);
    }
    if (isUndoCommand(actual)) {
      undoObjectCommand();
    } else {
      redoObjectCommand();
    }
    updateCommandPrompt();
    historyNavIndex_ = -1;
    historyDraft_.clear();
    reverseSearchActive_ = false;
    reverseSearchTerm_.clear();
    reverseSearchIndex_ = -1;
    return;
  }
  QString selectionError;
  actual = rewriteSelectedRangeCaptures(actual, selectionError);
  if (!selectionError.isEmpty()) {
    if (addToHistory) {
      addHistory(historyCommand);
    }
    commandBox_->appendExecutionResult(selectionError);
    updateCommandPrompt();
    historyNavIndex_ = -1;
    historyDraft_.clear();
    reverseSearchActive_ = false;
    reverseSearchTerm_.clear();
    return;
  }
  if (addToHistory && !actual.trimmed().isEmpty()) {
    addHistory(historyCommand);
  }

  const QStringList topLevelParts = splitTopLevelStatements(actual);
  if (allowUndoCheckpoint && shouldCreateObjectUndoCheckpoint(actual)) {
    // Single-destination commands can checkpoint just the value they replace.
    QString dest = AuxEngineFacade::playAssignmentDestination(actual.toStdString());
    if (dest.isEmpty() && topLevelParts.size() == 1)
      dest = kAsyncAssignment.match(actual.trimmed()).captured(1);
    ObjectUndoCheckpoint checkpoint = captureObjectUndoCheckpoint(historyCommand, dest);
    if (!checkpoint.label.isEmpty()) {
      undoStack_.push_back(std::move(checkpoint));
      pruneObjectUndoStack();
      clearRedoObjectUndoStack();
    } else {
      statusBar()->showMessage("Object undo checkpoint could not be created.", 2500);
    }
  }

  if (topLevelParts.size() > 1) {
    for (const QString& part : topLevelParts) {
      if (!part.trimmed().isEmpty()) {
        runCommandInternal(part, false, false);
      }
    }
    return;
  }

  QString graphicsOutput;
  if (!actual.trimmed().isEmpty() && tryHandleGraphicsCommand(actual, graphicsOutput)) {
    updateCommandPrompt();
    const QString trimmed = actual.trimmed();
    if (trimmed.endsWith(';')) {
      commandBox_->appendExecutionResult({});
    } else {
      commandBox_->appendExecutionResult(graphicsOutput);
    }
    historyNavIndex_ = -1;
    historyDraft_.clear();
    reverseSearchActive_ = false;
    reverseSearchTerm_.clear();
    reverseSearchIndex_ = -1;
    refreshVariables();
    refreshDebugView();
    reconcileScopedWindows();
    return;
  }
  const QString trimmedForRewrite = actual.trimmed();
  static const QRegularExpression kDotAssignPattern(
      R"(^([A-Za-z_][A-Za-z0-9_]*)\.([A-Za-z_][A-Za-z0-9_]*(?:\.[A-Za-z_][A-Za-z0-9_]*)*)\s*=)");
  const QRegularExpressionMatch dotAssignMatch = kDotAssignPattern.match(trimmedForRewrite);
  if (dotAssignMatch.hasMatch()) {
    const QString rootName = dotAssignMatch.captured(1);
    if (!rootName.isEmpty() && variableIsCell(rootName)) {
      engine_.deleteVar(rootName.toStdString());
      refreshVariables();
      reconcileScopedWindows();
    }
  }

  if (!actual.trimmed().isEmpty()) {
    auto result = engine_.eval(actual.toStdString());
    static const QRegularExpression kAsyncRecordAssign(
        R"(^\s*([A-Za-z_][A-Za-z0-9_]*)\s*=\s*record\s*\(.*\)\s*\.\s*([A-Za-z_][A-Za-z0-9_]*)\s*;?\s*$)");
    static const QRegularExpression kAsyncRecordExpr(
        R"(^\s*record\s*\(.*\)\s*\.\s*([A-Za-z_][A-Za-z0-9_]*)\s*;?\s*$)");
    const QRegularExpressionMatch asyncRecordMatch = kAsyncRecordAssign.match(actual.trimmed());
    const QRegularExpressionMatch asyncRecordExprMatch = kAsyncRecordExpr.match(actual.trimmed());
    // The engine binds the handle and its members. Only shorten the console preview.
    if (result.status == static_cast<int>(auxEvalStatus::AUX_EVAL_OK) &&
        lastStartedAsyncRecordHandle_ != 0 &&
        ((asyncRecordMatch.hasMatch() && asyncRecordMatch.captured(2) == lastStartedAsyncRecordCallback_) ||
         (asyncRecordExprMatch.hasMatch() && asyncRecordExprMatch.captured(1) == lastStartedAsyncRecordCallback_))) {
      result.output = QString("audio_record handle %1").arg(lastStartedAsyncRecordHandle_).toStdString();
    }
    updateCommandPrompt();
    const QString trimmed = actual.trimmed();
    const bool suppressEcho = trimmed.endsWith(';');
    const bool isOk = result.status == static_cast<int>(auxEvalStatus::AUX_EVAL_OK);
    if (!isOk) {
      lastEvalFailed_ = true;
    }
    if (suppressEcho && isOk) {
      commandBox_->appendExecutionResult({});
    } else {
      commandBox_->appendExecutionResult(QString::fromStdString(result.output));
    }
    historyNavIndex_ = -1;
    historyDraft_.clear();
    reverseSearchActive_ = false;
    reverseSearchTerm_.clear();
    reverseSearchIndex_ = -1;
  } else {
    updateCommandPrompt();
    commandBox_->appendExecutionResult({});
    historyNavIndex_ = -1;
    historyDraft_.clear();
    reverseSearchActive_ = false;
    reverseSearchTerm_.clear();
    reverseSearchIndex_ = -1;
  }

  refreshVariables();
  refreshDebugView();
  reconcileScopedWindows();
}

QString MainWindow::translateShorthandLines(const QString& text) const {
  const QStringList lines = text.split(QLatin1Char('\n'));
  QStringList result;
  result.reserve(lines.size());
  for (const QString& line : lines) {
    if (line.trimmed().startsWith(QStringLiteral("//"))) {
      result.append(translateShorthandLine(line));
    } else {
      result.append(line);
    }
  }
  return result.join(QLatin1Char('\n'));
}

// Shorthand grammar: "// name word1 [word2 ...]" avoids auxe's quoting
// requirement in the console. word1 ending in "(" selects function-call
// mode (word2+ become comma-separated args); otherwise word1+ are joined
// with "++" and assigned directly. Any word starting with "$" is emitted
// bare (a variable reference or number literal, per auxe's own grammar);
// auxe itself resolves which one it is and reports any type errors, so
// there is nothing to distinguish here on the AUXLAB2 side.
QString MainWindow::translateShorthandLine(const QString& line) const {
  const QString content = line.trimmed().mid(2);
  const QStringList words = content.split(QRegularExpression(R"(\s+)"), Qt::SkipEmptyParts);
  if (words.size() < 2) {
    return line;  // not a shorthand assignment; leave as an ordinary auxe comment
  }

  const QString& name = words.at(0);
  auto translateWord = [](const QString& word) -> QString {
    if (word.size() > 1 && word.startsWith(QLatin1Char('$'))) {
      return word.mid(1);
    }
    QString escaped = word;
    escaped.replace(QLatin1Char('"'), QStringLiteral("\"\""));
    return QLatin1Char('"') + escaped + QLatin1Char('"');
  };

  const QString& second = words.at(1);
  if (second.size() > 1 && second.endsWith(QLatin1Char('('))) {
    const QString funcName = second.left(second.size() - 1);
    QStringList args;
    for (int i = 2; i < words.size(); ++i) {
      args.append(translateWord(words.at(i)));
    }
    return QStringLiteral("%1=%2(%3)").arg(name, funcName, args.join(QStringLiteral(", ")));
  }

  QStringList pieces;
  for (int i = 1; i < words.size(); ++i) {
    pieces.append(translateWord(words.at(i)));
  }
  return QStringLiteral("%1=%2").arg(name, pieces.join(QStringLiteral("++")));
}

QString MainWindow::rewriteSelectedRangeCaptures(const QString& cmd, QString& error) const {
  QString out;
  out.reserve(cmd.size());

  bool inString = false;
  QChar quote;
  int i = 0;
  while (i < cmd.size()) {
    const QChar ch = cmd.at(i);
    if (inString) {
      out.append(ch);
      if (ch == quote) {
        if (i + 1 < cmd.size() && cmd.at(i + 1) == quote) {
          out.append(cmd.at(i + 1));
          i += 2;
          continue;
        }
        inString = false;
      }
      ++i;
      continue;
    }

    if (ch == QLatin1Char('"') || ch == QLatin1Char('\'')) {
      inString = true;
      quote = ch;
      out.append(ch);
      ++i;
      continue;
    }

    if (ch == QLatin1Char('/') && i + 1 < cmd.size() && cmd.at(i + 1) == QLatin1Char('/')) {
      out.append(cmd.mid(i));
      break;
    }

    const bool identStart = ch == QLatin1Char('_') || ch.isLetter();
    if (!identStart) {
      out.append(ch);
      ++i;
      continue;
    }

    const int start = i;
    ++i;
    while (i < cmd.size()) {
      const QChar c = cmd.at(i);
      if (c != QLatin1Char('_') && !c.isLetterOrNumber()) {
        break;
      }
      ++i;
    }

    const QString varName = cmd.mid(start, i - start);
    if (cmd.mid(i, 5) == QStringLiteral(".?sel")) {
      const int afterSel = i + 5;
      if (afterSel >= cmd.size() ||
          (cmd.at(afterSel) != QLatin1Char('_') && !cmd.at(afterSel).isLetterOrNumber())) {
        QString channelSelector;
        int afterShortcut = afterSel;
        for (const QString& selector : {QStringLiteral(".left"), QStringLiteral(".right")}) {
          if (cmd.mid(afterSel, selector.size()) != selector) {
            continue;
          }
          const int afterSelector = afterSel + selector.size();
          if (afterSelector < cmd.size() &&
              (cmd.at(afterSelector) == QLatin1Char('_') || cmd.at(afterSelector).isLetterOrNumber())) {
            continue;
          }
          channelSelector = selector.mid(1);
          afterShortcut = afterSelector;
          break;
        }
        const QString capture = selectedRangeCaptureExpression(varName, channelSelector);
        if (capture.isEmpty()) {
          error = QStringLiteral("Error: %1.?sel requires an open plot named %1.").arg(varName);
          return {};
        }
        out.append(capture);
        i = afterShortcut;
        continue;
      }
    }

    out.append(varName);
  }

  return out;
}

QString MainWindow::selectedRangeCaptureExpression(const QString& varName, const QString& channelSelector) const {
  const QString target = channelSelector.isEmpty() ? varName : QString("%1.%2").arg(varName, channelSelector);
  auto* window = graphicsManager_.findNamedFigure(varName);
  if (!window) {
    return {};
  }

  const auto selected = window->selectedRangeCapture();
  if (!selected.has_value()) {
    return QString("%1([])").arg(target);
  }

  if (variableIsAudio(varName)) {
    if (selected->endsAtSignalEnd) {
      return QString("%1(%2s~end)").arg(target, QString::number(selected->xStart, 'g', 17));
    }
    return QString("%1(%2s~%3s)")
        .arg(target, QString::number(selected->xStart, 'g', 17), QString::number(selected->xEnd, 'g', 17));
  }

  return QString("%1(%2:%3)")
      .arg(target,
           QString::number(static_cast<long long>(std::llround(selected->xStart))),
           QString::number(static_cast<long long>(std::llround(selected->xEnd))));
}

void MainWindow::appendConsoleMessage(const QString& text) {
  if (!commandBox_) {
    return;
  }
  const QString trimmed = text.trimmed();
  if (trimmed.isEmpty()) {
    return;
  }
  commandBox_->appendAsyncOutput(trimmed);
}

bool MainWindow::tryHandleGraphicsCommand(const QString& cmd, QString& output) {
  const QString trimmed = cmd.trimmed();
  if (trimmed.isEmpty()) {
    return false;
  }

  static const QRegularExpression kTrailingSemi(R"(;\s*$)");
  QString normalized = QString(trimmed).remove(kTrailingSemi).trimmed();
  QString lhs;
  static const QRegularExpression kAssignPattern(R"(^([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.+)$)");
  const QRegularExpressionMatch assignMatch = kAssignPattern.match(normalized);
  if (assignMatch.hasMatch()) {
    lhs = assignMatch.captured(1).trimmed();
    normalized = assignMatch.captured(2).trimmed();
  }

  // A graphics handle probe may evaluate its argument. Starting or stopping
  // audio, or launching a producer, must happen exactly once in the evaluator.
  static const QRegularExpression audioCommand(R"(^(?:play|streamplay|stop|pause|resume)\s*\()");
  if (audioCommand.match(normalized).hasMatch() || kAsyncAssignment.match(trimmed).hasMatch()) {
    return false;
  }

  static const QRegularExpression kMethodAxesNoArg(R"(^([A-Za-z_][A-Za-z0-9_]*)\.axes\s*\(\s*\)$)");
  static const QRegularExpression kMethodDeleteNoArg(R"(^([A-Za-z_][A-Za-z0-9_]*)\.delete(?:\s*\(\s*\))?$)");
  static const QRegularExpression kMethodPlotNoArg(R"(^([A-Za-z_][A-Za-z0-9_]*)\.plot$)");
  static const QRegularExpression kMethodPlot(R"(^([A-Za-z_][A-Za-z0-9_]*)\.plot\s*\((.*)\)$)");
  static const QRegularExpression kMethodLine(R"(^([A-Za-z_][A-Za-z0-9_]*)\.line\s*\((.*)\)$)");
  static const QRegularExpression kMethodText(R"(^([A-Za-z_][A-Za-z0-9_]*)\.text\s*\((.*)\)$)");
  if (const auto methodPlotNoArgMatch = kMethodPlotNoArg.match(normalized); methodPlotNoArgMatch.hasMatch()) {
    const QString rewritten = QString("plot(%1)").arg(methodPlotNoArgMatch.captured(1));
    const EvalResult result = engine_.eval((lhs.isEmpty() ? rewritten : QString("%1=%2").arg(lhs, rewritten)).toStdString());
    output = QString::fromStdString(result.output);
    return true;
  }
  if (const auto methodAxesMatch = kMethodAxesNoArg.match(normalized); methodAxesMatch.hasMatch()) {
    normalized = QString("axes(%1)").arg(methodAxesMatch.captured(1));
  } else if (const auto methodDeleteMatch = kMethodDeleteNoArg.match(normalized); methodDeleteMatch.hasMatch()) {
    normalized = QString("delete(%1)").arg(methodDeleteMatch.captured(1));
  } else if (const auto methodPlotMatch = kMethodPlot.match(normalized); methodPlotMatch.hasMatch()) {
    normalized = QString("plot(%1, %2)").arg(methodPlotMatch.captured(1), methodPlotMatch.captured(2).trimmed());
  } else if (const auto methodLineMatch = kMethodLine.match(normalized); methodLineMatch.hasMatch()) {
    normalized = QString("line(%1, %2)").arg(methodLineMatch.captured(1), methodLineMatch.captured(2).trimmed());
  } else if (const auto methodTextMatch = kMethodText.match(normalized); methodTextMatch.hasMatch()) {
    normalized = QString("text(%1, %2)").arg(methodTextMatch.captured(1), methodTextMatch.captured(2).trimmed());
  }

  static const QRegularExpression kAxesHandleVarDirect(R"(^axes\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)$)");
  if (const auto axesHandleVarMatch = kAxesHandleVarDirect.match(normalized); axesHandleVarMatch.hasMatch()) {
    const QString handleVar = axesHandleVarMatch.captured(1);
    const auto vars = engine_.listVariables();
    const auto it = std::find_if(vars.begin(), vars.end(), [&](const VarSnapshot& snap) {
      return QString::fromStdString(snap.name) == handleVar && snap.typeTag == "HNDL";
    });
    if (it != vars.end()) {
      const auto scalar = engine_.getScalarValue(handleVar.toStdString());
      if (scalar.has_value()) {
        const double rounded = std::llround(*scalar);
        if (rounded > 0 && std::fabs(*scalar - rounded) <= 1e-9) {
          const auto handleId = static_cast<std::uint64_t>(rounded);
          std::string err;
          const auto axesId = createGraphicsAxesFromHandle(handleId, err);
          if (axesId != 0) {
            output = graphicsHandleText(axesId);
            if (!lhs.isEmpty()) {
              engine_.setHandleValues(lhs.toStdString(), {axesId});
            }
            return true;
          }
        }
      }
    }
  }

  static const QRegularExpression kAxesCallForAuxe(R"(^axes\s*\((.*)\)$)");
  static const QRegularExpression kFigureCallForAuxe(R"(^figure\s*\((.*)\)$)");
  static const QRegularExpression kFigureNoArgForBridge(R"(^figure\s*\(\s*\)$)");
  static const QRegularExpression kPlotCallForBridgeOrAuxe(R"(^plot\s*\((.*)\)$)");
  static const QRegularExpression kLineCallForAuxe(R"(^line\s*\((.*)\)$)");
  static const QRegularExpression kDeleteCallForAuxe(R"(^delete\s*\((.*)\)$)");
  bool figureStringForBridge = false;
  if (const auto figureCallMatch = kFigureCallForAuxe.match(normalized); figureCallMatch.hasMatch()) {
    const QStringList figureArgs = splitTopLevelArgs(figureCallMatch.captured(1).trimmed());
    figureStringForBridge = figureArgs.size() == 1 && isQuotedStringLiteral(figureArgs.front());
  }
  bool simplePlotForAuxe = false;
  if (const auto plotCallMatch = kPlotCallForBridgeOrAuxe.match(normalized); plotCallMatch.hasMatch()) {
    const QStringList plotArgs = splitTopLevelArgs(plotCallMatch.captured(1).trimmed());
    if (plotArgs.size() == 1) {
      simplePlotForAuxe = isSimpleIdentifier(plotArgs[0]);
    } else if (plotArgs.size() == 2) {
      if (isQuotedStringLiteral(plotArgs[1])) {
        simplePlotForAuxe = isSimpleIdentifier(plotArgs[0]);
      } else {
        simplePlotForAuxe = isSimpleIdentifier(plotArgs[1]);
      }
    } else if (plotArgs.size() == 3) {
      simplePlotForAuxe = isQuotedStringLiteral(plotArgs[2]) && isSimpleIdentifier(plotArgs[1]);
    }
  }
  // Let auxe own migrated special variables and builtin forms. More complex
  // expressions such as gcf.color still route through the existing auxlab2 bridge.
  if (normalized == "figure" || normalized == "axes" ||
      (kFigureCallForAuxe.match(normalized).hasMatch() &&
       !kFigureNoArgForBridge.match(normalized).hasMatch() &&
       !figureStringForBridge) ||
      simplePlotForAuxe ||
      kLineCallForAuxe.match(normalized).hasMatch()) {
    return false;
  }

  auto finalizeOutput = [this, &lhs, &output](const QString& value) {
    output = value;
    if (!lhs.isEmpty() && !value.startsWith(QStringLiteral("Error:"))) {
      const QString assignExpr = QString("%1=%2").arg(lhs, value);
      engine_.eval(assignExpr.toStdString());
    }
    return true;
  };

  auto finalizeHandleOutput = [this, &lhs, &output](const std::vector<std::uint64_t>& ids, const QString& display) {
    output = display;
    if (!lhs.isEmpty()) {
      engine_.setHandleValues(lhs.toStdString(), ids);
    }
    return true;
  };

  static const QRegularExpression kQuotedFigureLookup(R"(^figure\s*\(\s*\"([^\"]*)\"\s*\)$)");
  if (const auto namedFigureMatch = kQuotedFigureLookup.match(normalized); namedFigureMatch.hasMatch()) {
    const QString path = namedFigureMatch.captured(1);
    if (path.isEmpty() || !variableSupportsSignalDisplay(path)) {
      return finalizeOutput(QString("Error: variable not plottable: %1").arg(path));
    }
    if (auto* existingScoped = findSignalGraphWindow(path, engine_.activeContext())) {
      focusWindow(existingScoped);
      graphicsManager_.markFocused(existingScoped);
      return finalizeHandleOutput({existingScoped->graphicsModel().figure().common.id},
                                  graphicsHandleText(existingScoped->graphicsModel().figure().common.id));
    }
    if (auto* existing = graphicsManager_.findNamedFigure(path)) {
      focusWindow(existing);
      graphicsManager_.markFocused(existing);
      return finalizeHandleOutput({existing->graphicsModel().figure().common.id},
                                  graphicsHandleText(existing->graphicsModel().figure().common.id));
    }
    return finalizeOutput(QStringLiteral("[]"));
  }

  auto resolveHandleId = [this](const QString& text, std::uint64_t& outId, QString* sourceVar = nullptr) -> bool {
    const QString trimmedText = text.trimmed();
    if (trimmedText == "gcf") {
      outId = graphicsManager_.currentFigureId();
      if (sourceVar) {
        sourceVar->clear();
      }
      return outId != 0;
    }
    if (trimmedText == "gca") {
      outId = graphicsManager_.currentAxesId();
      if (sourceVar) {
        sourceVar->clear();
      }
      return outId != 0;
    }
    bool localOk = false;
    const auto directId = trimmedText.toULongLong(&localOk);
    if (localOk && directId > 0) {
      outId = directId;
      if (sourceVar) {
        sourceVar->clear();
      }
      return true;
    }

    static const QRegularExpression kFigureOfIdentifier(R"(^figure\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)\s*\)$)");
    if (const auto figMatch = kFigureOfIdentifier.match(trimmedText); figMatch.hasMatch()) {
      const QString varName = figMatch.captured(1);
      const auto varType = engine_.getValueType(varName.toStdString());
      const bool isHandleVar = varType.has_value() && (*varType & kDisplayTypebitHandle) != 0;
      if (!isHandleVar) {
        // figure(dataVar) has no native handle-probing path that doesn't re-execute
        // figure() for real (creating a duplicate window); resolve it the same way
        // figure("dataVar") does instead, against the window already showing it.
        SignalGraphWindow* window = findSignalGraphWindow(varName, engine_.activeContext());
        if (!window) {
          window = graphicsManager_.findNamedFigure(varName);
        }
        if (!window) {
          return false;
        }
        outId = window->graphicsModel().figure().common.id;
        if (sourceVar) {
          sourceVar->clear();
        }
        return outId != 0;
      }
    }

    if (const auto pathIds = graphicsHandlePathIds(trimmedText); pathIds.has_value() && pathIds->size() == 1) {
      outId = pathIds->front();
      if (sourceVar) {
        sourceVar->clear();
      }
      return outId != 0;
    }

    auto getScalarHandleValue = [this](const QString& expr) -> std::optional<double> {
      const auto directType = engine_.getValueType(expr.toStdString());
      if (directType.has_value()) {
        if ((*directType & kDisplayTypebitHandle) == 0) {
          return std::nullopt;
        }
        return engine_.getScalarValue(expr.toStdString());
      }

      const QString tmpVar = nextGraphicsTempName();
      const EvalResult evalResult = engine_.eval(QString("%1=%2").arg(tmpVar, expr).toStdString());
      if (evalResult.status != static_cast<int>(auxEvalStatus::AUX_EVAL_OK)) {
        engine_.deleteVar(tmpVar.toStdString());
        return std::nullopt;
      }

      const auto tmpType = engine_.getValueType(tmpVar.toStdString());
      if (!tmpType.has_value() || (*tmpType & kDisplayTypebitHandle) == 0) {
        engine_.deleteVar(tmpVar.toStdString());
        return std::nullopt;
      }
      const auto scalar = engine_.getScalarValue(tmpVar.toStdString());
      engine_.deleteVar(tmpVar.toStdString());
      return scalar;
    };

    const auto scalar = getScalarHandleValue(trimmedText);
    if (!scalar.has_value()) return false;

    const double rounded = std::llround(*scalar);
    if (rounded <= 0 || std::fabs(*scalar - rounded) > 1e-9) {
      return false;
    }

    outId = static_cast<std::uint64_t>(rounded);
    if (sourceVar && isSimpleIdentifier(trimmedText)) {
      *sourceVar = trimmedText;
    } else if (sourceVar) {
      sourceVar->clear();
    }
    return true;
  };

  auto isKnownHandleVariable = [this](const QString& expr) -> bool {
    if (expr == "gcf" || expr == "gca") {
      return true;
    }
    if (!isSimpleIdentifier(expr)) {
      return false;
    }
    const auto vars = engine_.listVariables();
    const auto it = std::find_if(vars.begin(), vars.end(), [&](const VarSnapshot& snap) {
      return QString::fromStdString(snap.name) == expr;
    });
    return it != vars.end() && it->typeTag == "HNDL";
  };

  auto emptyGraphicsRootError = [](const QString& expr) -> QString {
    const QString trimmed = expr.trimmed();
    if (trimmed == "gcf") {
      return QStringLiteral("Error: no current figure.");
    }
    if (trimmed == "gca") {
      return QStringLiteral("Error: no current axes.");
    }
    return QString();
  };

  auto isGraphicsHandleId = [this](std::uint64_t handleId) -> bool {
    if (handleId == 0) {
      return false;
    }
    return graphicsManager_.findFigureById(handleId) != nullptr ||
           graphicsManager_.findAxesOwner(handleId) != nullptr ||
           graphWindowForHandle(handleId) != nullptr;
  };

  auto evaluateVectorExpr = [this](const QString& expr) -> std::optional<QVector<double>> {
    const QString tmpVar = nextGraphicsTempName();
    const EvalResult evalResult = engine_.eval(QString("%1=%2").arg(tmpVar, expr).toStdString());
    if (evalResult.status != static_cast<int>(auxEvalStatus::AUX_EVAL_OK)) {
      engine_.deleteVar(tmpVar.toStdString());
      return std::nullopt;
    }
    auto values = engine_.getNumericVector(tmpVar.toStdString());
    engine_.deleteVar(tmpVar.toStdString());
    return values;
  };

  auto evaluateGraphicsVectorExpr = [&](const QString& expr) -> std::optional<QVector<double>> {
    QVector<double> direct;
    if (parseDoubleVectorExpr(expr, direct)) {
      return direct;
    }

    static const QRegularExpression kHandleGetExprPattern(R"(^(.+)\.([A-Za-z_][A-Za-z0-9_]*)$)");
    if (const auto getMatch = kHandleGetExprPattern.match(expr.trimmed()); getMatch.hasMatch()) {
      std::uint64_t sourceHandleId = 0;
      if (resolveHandleId(getMatch.captured(1).trimmed(), sourceHandleId) && isGraphicsHandleId(sourceHandleId)) {
        const QString value = graphicsHandleProperty(sourceHandleId, getMatch.captured(2));
        QVector<double> values;
        if (!value.startsWith(QStringLiteral("Error:")) && parseDoubleVectorExpr(value, values)) {
          return values;
        }
      }
    }

    return evaluateVectorExpr(expr);
  };

  auto evaluateGraphicsExpr = [this](const QString& expr) -> std::optional<QString> {
    const QString tmpVar = nextGraphicsTempName();
    const EvalResult evalResult = engine_.eval(QString("%1=%2").arg(tmpVar, expr).toStdString());
    if (evalResult.status != static_cast<int>(auxEvalStatus::AUX_EVAL_OK)) {
      engine_.deleteVar(tmpVar.toStdString());
      return std::nullopt;
    }
    const auto scalar = engine_.getScalarValue(tmpVar.toStdString());
    if (scalar.has_value()) {
      engine_.deleteVar(tmpVar.toStdString());
      return QString::number(*scalar, 'g', 15);
    }
    const auto values = engine_.getNumericVector(tmpVar.toStdString());
    engine_.deleteVar(tmpVar.toStdString());
    if (values.has_value()) {
      return formatDoubleVector(*values);
    }
    return std::nullopt;
  };

  auto handleSetter = [&](std::uint64_t handleId, const QString& prop, const QString& rhs) -> QString {
    SignalGraphWindow* owner = graphWindowForHandle(handleId);
    if (!owner) {
      return QString("Error: graphics handle not found: %1").arg(handleId);
    }

    auto& model = owner->graphicsModelMutable();
    const QString key = prop.trimmed().toLower();
    const auto figureId = model.figure().common.id;
    bool needsRefresh = true;

    auto setCommon = [&](GraphicsObjectCommon& common) -> bool {
      if (key == "pos") {
        std::array<double, 4> pos{};
        if (!parseMatlabPosVector(rhs, pos)) return false;
        common.pos = pos;
        return true;
      }
      if (key == "color") {
        QVector<double> vals;
        if (!parseDoubleVectorExpr(rhs, vals) || vals.size() != 3) return false;
        common.color = QColor::fromRgbF(vals[0], vals[1], vals[2]);
        return true;
      }
      if (key == "visible") {
        bool visible = false;
        if (!parseBoolExpr(rhs, visible)) return false;
        common.visible = visible;
        return true;
      }
      return false;
    };

    if (handleId == figureId) {
      if (key == "selrange") {
        QVector<double> vals;
        if (rhs.trimmed() == QStringLiteral("[]")) {
          owner->clearSelectedRange();
          return QStringLiteral("[]");
        }
        const auto maybeVals = evaluateGraphicsVectorExpr(rhs);
        if (!maybeVals.has_value()) {
          return QString("Error: invalid figure property value for %1").arg(prop);
        }
        vals = *maybeVals;
        if (vals.size() != 2) {
          return QString("Error: invalid figure property value for %1").arg(prop);
        }
        const auto* axes = model.leftChannelAxes();
        if (!axes || !owner->setSelectedRange(axes->common.id, vals[0], vals[1])) {
          return QString("Error: invalid figure property value for %1").arg(prop);
        }
        return QStringLiteral("[]");
      }
      if (key == "pos") {
        std::array<double, 4> pos{};
        if (!parseMatlabPosVector(rhs, pos)) {
          return QString("Error: unsupported or invalid figure property assignment: %1").arg(prop);
        }
        model.figureMutable().common.pos = pos;
        owner->applyFigurePos(pos);
        return QStringLiteral("[]");
      }
      if (!setCommon(model.figureMutable().common)) {
        return QString("Error: unsupported or invalid figure property assignment: %1").arg(prop);
      }
      owner->refreshGraphics();
      return QStringLiteral("[]");
    }
    if (auto* axes = model.axesByIdMutable(handleId)) {
      if (setCommon(axes->common)) {
        owner->refreshGraphics();
        return QStringLiteral("[]");
      }
      if (key == "box") {
        bool value = false;
        if (!parseBoolExpr(rhs, value)) return QString("Error: invalid axes property value for %1").arg(prop);
        axes->box = value;
      } else if (key == "linewidth") {
        bool okNum = false;
        const int value = rhs.trimmed().toInt(&okNum);
        if (!okNum) return QString("Error: invalid axes property value for %1").arg(prop);
        axes->lineWidth = value;
      } else if (key == "xlim" || key == "ylim") {
        QVector<double> vals;
        if (!parseDoubleVectorExpr(rhs, vals) || vals.size() != 2) return QString("Error: invalid axes property value for %1").arg(prop);
        if (key == "xlim") {
          owner->setAxesXLim(handleId, {vals[0], vals[1]});
        } else {
          owner->setAxesYLim(handleId, {vals[0], vals[1]});
        }
      } else if (key == "selrange") {
        if (rhs.trimmed() == QStringLiteral("[]")) {
          owner->clearSelectedRange(handleId);
          return QStringLiteral("[]");
        }
        const auto vals = evaluateGraphicsVectorExpr(rhs);
        if (!vals.has_value() || vals->size() != 2 || !owner->setSelectedRange(handleId, (*vals)[0], (*vals)[1])) {
          return QString("Error: invalid axes property value for %1").arg(prop);
        }
      } else if (key == "fontname" || key == "xscale" || key == "yscale") {
        if (!isQuotedStringLiteral(rhs)) return QString("Error: invalid axes property value for %1").arg(prop);
        const QString value = unquoteStringLiteral(rhs);
        if (key == "fontname") axes->fontName = value;
        else if (key == "xscale") axes->xscale = value;
        else axes->yscale = value;
      } else if (key == "fontsize") {
        bool okNum = false;
        const int value = rhs.trimmed().toInt(&okNum);
        if (!okNum) return QString("Error: invalid axes property value for %1").arg(prop);
        axes->fontSize = value;
      } else if (key == "xgrid" || key == "ygrid") {
        bool value = false;
        if (!parseBoolExpr(rhs, value)) return QString("Error: invalid axes property value for %1").arg(prop);
        if (key == "xgrid") axes->xgrid = value; else axes->ygrid = value;
      } else {
        return QString("Error: unsupported or invalid axes property assignment: %1").arg(prop);
      }
      owner->refreshGraphics();
      return QStringLiteral("[]");
    }
    if (auto* line = model.lineByIdMutable(handleId)) {
      if (setCommon(line->common)) {
        owner->refreshGraphics();
        return QStringLiteral("[]");
      }
      if (key == "xdata" || key == "ydata") {
        auto values = evaluateVectorExpr(rhs);
        if (!values.has_value()) return QString("Error: invalid line property value for %1").arg(prop);
        if (key == "xdata") line->xdata = *values; else line->ydata = *values;
        if (line->xdata.size() != line->ydata.size()) return QStringLiteral("Error: xdata and ydata must have the same length.");
      } else if (key == "linewidth" || key == "markersize") {
        bool okNum = false;
        const int value = rhs.trimmed().toInt(&okNum);
        if (!okNum) return QString("Error: invalid line property value for %1").arg(prop);
        if (key == "linewidth") line->lineWidth = value; else line->markerSize = value;
      } else if (key == "linestyle" || key == "marker") {
        if (!isQuotedStringLiteral(rhs)) return QString("Error: invalid line property value for %1").arg(prop);
        const QString value = unquoteStringLiteral(rhs);
        if (key == "linestyle") line->lineStyle = value; else line->marker = value;
      } else {
        return QString("Error: unsupported or invalid line property assignment: %1").arg(prop);
      }
      owner->refreshGraphics();
      return QStringLiteral("[]");
    }
    if (auto* text = model.textByIdMutable(handleId)) {
      if (setCommon(text->common)) {
        owner->refreshGraphics();
        return QStringLiteral("[]");
      }
      if (key == "fontname" || key == "string") {
        if (!isQuotedStringLiteral(rhs)) return QString("Error: invalid text property value for %1").arg(prop);
        const QString value = unquoteStringLiteral(rhs);
        if (key == "fontname") text->fontName = value; else text->stringValue = value;
      } else if (key == "fontsize") {
        bool okNum = false;
        const int value = rhs.trimmed().toInt(&okNum);
        if (!okNum) return QString("Error: invalid text property value for %1").arg(prop);
        text->fontSize = value;
      } else {
        return QString("Error: unsupported or invalid text property assignment: %1").arg(prop);
      }
      owner->refreshGraphics();
      return QStringLiteral("[]");
    }
    return QString("Error: graphics handle not found: %1").arg(handleId);
  };

  static const QRegularExpression kHandleCompoundSetPattern(R"(^(.+)\.([A-Za-z_][A-Za-z0-9_]*)\s*(\+=|-=|\*=|/=)\s*(.+)$)");
  if (const auto compoundSetMatch = kHandleCompoundSetPattern.match(normalized); compoundSetMatch.hasMatch()) {
    const QString rootExpr = compoundSetMatch.captured(1).trimmed();
    const QString prop = compoundSetMatch.captured(2);
    const QString op = compoundSetMatch.captured(3).left(1);
    const QString rhs = compoundSetMatch.captured(4).trimmed();
    std::uint64_t handleId = 0;
    if (!resolveHandleId(rootExpr, handleId)) {
      const QString rootError = emptyGraphicsRootError(rootExpr);
      if (!rootError.isEmpty()) {
        return finalizeOutput(rootError);
      }
      return false;
    }
    if (!isGraphicsHandleId(handleId)) {
      return false;
    }
    const QString currentValue = graphicsHandleProperty(handleId, prop);
    if (currentValue.startsWith(QStringLiteral("Error:"))) {
      output = currentValue;
      return true;
    }
    const auto computedValue = evaluateGraphicsExpr(QString("(%1)%2(%3)").arg(currentValue, op, rhs));
    if (!computedValue.has_value()) {
      return finalizeOutput(QString("Error: invalid graphics property expression for %1").arg(prop));
    }
    const QString result = handleSetter(handleId, prop, *computedValue);
    output = result;
    return true;
  }

  static const QRegularExpression kHandleSetPattern(R"(^(.+)\.([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.+)$)");
  if (const auto setMatch = kHandleSetPattern.match(normalized); setMatch.hasMatch()) {
    std::uint64_t handleId = 0;
    const QString rootExpr = setMatch.captured(1).trimmed();
    if (!resolveHandleId(rootExpr, handleId)) {
      const QString rootError = emptyGraphicsRootError(rootExpr);
      if (!rootError.isEmpty()) {
        return finalizeOutput(rootError);
      }
      return false;
    }
    if (!isGraphicsHandleId(handleId)) {
      return false;
    }
    const QString result = handleSetter(handleId, setMatch.captured(2), setMatch.captured(3).trimmed());
    output = result;
    return true;
  }

  static const QRegularExpression kHandleGetPattern(R"(^(.+)\.([A-Za-z_][A-Za-z0-9_]*)$)");
  if (const auto getMatch = kHandleGetPattern.match(normalized); getMatch.hasMatch()) {
    std::uint64_t handleId = 0;
    const QString rootExpr = getMatch.captured(1).trimmed();
    if (!resolveHandleId(rootExpr, handleId)) {
      const QString rootError = emptyGraphicsRootError(rootExpr);
      if (!rootError.isEmpty()) {
        return finalizeOutput(rootError);
      }
      return false;
    }
    if (!isGraphicsHandleId(handleId)) {
      return false;
    }
    const QString prop = getMatch.captured(2);
    const QString value = graphicsHandleProperty(handleId, prop);
    if (!lhs.isEmpty()) {
      if (const auto refIds = graphicsHandleReferenceIds(handleId, prop); refIds.has_value()) {
        return finalizeHandleOutput(*refIds, value);
      }
    }
    return finalizeOutput(value);
  }

  if (!normalized.isEmpty() && !normalized.contains(QRegularExpression(R"(^\d+$)"))) {
    std::uint64_t handleId = 0;
    const bool knownHandleRoot = isKnownHandleVariable(normalized) ||
                                 normalized.contains('.') ||
                                 normalized.contains('(') ||
                                 normalized.contains('{') ||
                                 normalized == "gcf" ||
                                 normalized == "gca";
    if (knownHandleRoot) {
      const QString rootError = emptyGraphicsRootError(normalized);
      if (!rootError.isEmpty()) {
        return finalizeOutput(rootError);
      }
    }
    if (knownHandleRoot && resolveHandleId(normalized, handleId) && graphWindowForHandle(handleId)) {
      if (!lhs.isEmpty()) {
        return finalizeHandleOutput({handleId}, graphicsHandleText(handleId));
      }
      return finalizeOutput(graphicsHandleDump(handleId));
    }
  }

  if (normalized == "figure") {
    auto* window = createEmptyFigureWindow(graphicsManager_.nextUnnamedFigureTitle());
    const std::uint64_t id = window ? window->graphicsModel().figure().common.id : 0;
    return finalizeHandleOutput(id == 0 ? std::vector<std::uint64_t>{} : std::vector<std::uint64_t>{id}, graphicsHandleText(id));
  }

  if (normalized == "gcf") {
    const std::uint64_t id = graphicsManager_.currentFigureId();
    return finalizeHandleOutput(id == 0 ? std::vector<std::uint64_t>{} : std::vector<std::uint64_t>{id}, graphicsHandleText(id));
  }
  if (normalized == "gca") {
    const std::uint64_t id = graphicsManager_.currentAxesId();
    return finalizeHandleOutput(id == 0 ? std::vector<std::uint64_t>{} : std::vector<std::uint64_t>{id}, graphicsHandleText(id));
  }

  static const QRegularExpression kFigureCall(R"(^figure\s*\((.*)\)$)");
  static const QRegularExpression kFigureNoArg(R"(^figure\s*\(\s*\)$)");
  static const QRegularExpression kPlotCall(R"(^plot\s*\((.*)\)$)");
  static const QRegularExpression kLineCall(R"(^line\s*\((.*)\)$)");
  static const QRegularExpression kTextCall(R"(^text\s*\((.*)\)$)");
  static const QRegularExpression kAxesCall(R"(^axes\s*\((.*)\)$)");
  static const QRegularExpression kDeleteCall(R"(^delete\s*\((.*)\)$)");
  if (kFigureNoArg.match(normalized).hasMatch()) {
    auto* window = createEmptyFigureWindow(graphicsManager_.nextUnnamedFigureTitle());
    const std::uint64_t id = window ? window->graphicsModel().figure().common.id : 0;
    return finalizeHandleOutput(id == 0 ? std::vector<std::uint64_t>{} : std::vector<std::uint64_t>{id}, graphicsHandleText(id));
  }

  bool ok = false;

  const QRegularExpressionMatch axesMatch = kAxesCall.match(normalized);
  if (axesMatch.hasMatch()) {
    const QString axesArg = axesMatch.captured(1).trimmed();
    if (axesArg.isEmpty()) {
      std::string err;
      const auto axesId = createGraphicsAxes(err);
      if (axesId == 0) {
        return finalizeOutput(QString::fromStdString(err.empty() ? std::string("Failed to create axes.") : err));
      }
      return finalizeHandleOutput({axesId}, graphicsHandleText(axesId));
    }

    std::array<double, 4> axesPos{};
    if (parseMatlabPosVector(axesArg, axesPos)) {
      SignalGraphWindow* window = graphicsManager_.currentFigureWindow();
      if (!window) {
        window = createEmptyFigureWindow(graphicsManager_.nextUnnamedFigureTitle());
      }
      const auto axesId = window->addAxes(axesPos);
      window->selectAxes(axesId);
      graphicsManager_.markFocused(window);
      focusWindow(window);
      return finalizeHandleOutput({axesId}, graphicsHandleText(axesId));
    }

    std::uint64_t axesOrFigureId = 0;
    if (!resolveHandleId(axesArg, axesOrFigureId)) {
      return finalizeOutput(QString("Error: invalid axes argument: %1").arg(axesArg));
    }

    std::string err;
    const auto axesId = createGraphicsAxesFromHandle(axesOrFigureId, err);
    if (axesId == 0) {
      return finalizeOutput(QString::fromStdString(err.empty()
                                                       ? std::string("Error: figure/axes handle not found: ") + axesArg.toStdString()
                                                       : err));
    }
    return finalizeHandleOutput({axesId}, graphicsHandleText(axesId));
  }

  const QRegularExpressionMatch plotMatch = kPlotCall.match(normalized);
  if (plotMatch.hasMatch()) {
    const QStringList args = splitTopLevelArgs(plotMatch.captured(1).trimmed());
    if (args.isEmpty() || args.size() > 3) {
      return finalizeOutput(QStringLiteral("Error: currently supported forms are plot(x), plot(x,\"style\"), plot(h,x), and plot(h,x,\"style\")."));
    }

    QString expr;
    SignalGraphWindow* targetWindow = nullptr;
    QString styleArg;
    if (args.size() == 1) {
      expr = args.front();
    } else if (args.size() == 2) {
      if (isQuotedStringLiteral(args[1])) {
        expr = args[0];
        styleArg = unquoteStringLiteral(args[1]);
      } else {
        expr = args[1];
        std::uint64_t maybeId = 0;
        if (!resolveHandleId(args.front(), maybeId)) {
          return finalizeOutput(QStringLiteral("Error: currently supported forms are plot(x), plot(x,\"style\"), plot(h,x), and plot(h,x,\"style\")."));
        }
        targetWindow = graphicsManager_.findFigureById(maybeId);
        if (!targetWindow) {
          return finalizeOutput(QString("Error: figure handle not found: %1").arg(args.front()));
        }
      }
    } else if (args.size() == 3) {
      std::uint64_t maybeId = 0;
      if (!resolveHandleId(args.front(), maybeId)) {
        return finalizeOutput(QStringLiteral("Error: currently supported forms are plot(x), plot(x,\"style\"), plot(h,x), and plot(h,x,\"style\")."));
      }
      targetWindow = graphicsManager_.findFigureById(maybeId);
      if (!targetWindow) {
        return finalizeOutput(QString("Error: figure handle not found: %1").arg(args.front()));
      }
      expr = args[1];
      if (!isQuotedStringLiteral(args[2])) {
        return finalizeOutput(QStringLiteral("Error: plot style must be a quoted string."));
      }
      styleArg = unquoteStringLiteral(args[2]);
    }

    PlotStyleSpec styleSpec;
    if (!styleArg.isEmpty()) {
      styleSpec = parsePlotStyleString(styleArg);
      if (!styleSpec.valid) {
        return finalizeOutput(QString("Error: invalid plot style: \"%1\"").arg(styleArg));
      }
    }

    const QString tmpVar = nextGraphicsTempName();
    const QString assignExpr = QString("%1=%2").arg(tmpVar, expr);
    const EvalResult evalResult = engine_.eval(assignExpr.toStdString());
    if (evalResult.status != static_cast<int>(auxEvalStatus::AUX_EVAL_OK)) {
      engine_.deleteVar(tmpVar.toStdString());
      return finalizeOutput(QString::fromStdString(evalResult.output).trimmed().isEmpty()
                                ? QString("Error: failed to evaluate plot expression: %1").arg(expr)
                                : QString::fromStdString(evalResult.output));
    }

    auto sig = engine_.getSignalData(tmpVar.toStdString());
    engine_.deleteVar(tmpVar.toStdString());
    if (!sig) {
      return finalizeOutput(QString("Error: plot expression is not plottable: %1").arg(expr));
    }

    if (!targetWindow) {
      targetWindow = createSignalFigureWindow(
          graphicsManager_.nextUnnamedFigureTitle(), graphSignalDataForDisplay(sig), false, QString(), false);
    } else {
      targetWindow->updateData(graphSignalDataForDisplay(sig));
      focusWindow(targetWindow);
      graphicsManager_.markFocused(targetWindow);
    }
    if (!sig->isAudio && !sig->channels.empty()) {
      const int expectedLength = static_cast<int>(sig->channels.front().samples.size());
      if (const auto xdata = extractRangeXData(expr, expectedLength); xdata.has_value()) {
        targetWindow->applyXDataToAllLines(*xdata);
      }
    }
    if (!styleArg.isEmpty()) {
      targetWindow->applyStyleToAllLines(styleSpec.hasColor ? std::optional<QColor>(styleSpec.color) : std::nullopt,
                                         styleSpec.marker,
                                         styleSpec.lineStyle);
    }
    const std::uint64_t id = targetWindow ? targetWindow->graphicsModel().figure().common.id : 0;
    progressivePlots_.erase(id);
    if (auto source = engine_.progressiveAudio(expr.trimmed().toStdString()))
      progressivePlots_[id] = {targetWindow, source, sig->channels.front().samples.size()};
    return finalizeHandleOutput(id == 0 ? std::vector<std::uint64_t>{} : std::vector<std::uint64_t>{id}, graphicsHandleText(id));
  }

  const QRegularExpressionMatch deleteMatch = kDeleteCall.match(normalized);
  if (deleteMatch.hasMatch()) {
    const QString arg = deleteMatch.captured(1).trimmed();
    if (arg.isEmpty()) {
      return finalizeOutput(QStringLiteral("Error: delete() requires a graphics handle."));
    }

    std::uint64_t objectId = 0;
    QString sourceVar;
    if (!resolveHandleId(arg, objectId, &sourceVar)) {
      return finalizeOutput(QString("Error: invalid graphics handle: %1").arg(arg));
    }

    if (auto* figure = graphicsManager_.findFigureById(objectId)) {
      const bool deletingCurrent = (graphicsManager_.currentFigureWindow() == figure);
      if (deletingCurrent) {
        graphicsManager_.clearCurrentWindow(figure);
      }
      figure->close();
      if (!sourceVar.isEmpty()) {
        engine_.eval(QString("%1=[]").arg(sourceVar).toStdString());
      }
      return finalizeOutput(QStringLiteral("[]"));
    }

    if (auto* owner = graphicsManager_.findAxesOwner(objectId)) {
      const bool deletingCurrentAxes = (graphicsManager_.currentFigureWindow() == owner &&
                                        graphicsManager_.currentAxesId() == objectId);
      if (!owner->removeAxes(objectId)) {
        return finalizeOutput(QString("Error: graphics handle not found: %1").arg(arg));
      }
      if (deletingCurrentAxes) {
        graphicsManager_.markFocused(owner);
      }
      if (!sourceVar.isEmpty()) {
        engine_.eval(QString("%1=[]").arg(sourceVar).toStdString());
      }
      return finalizeOutput(QStringLiteral("[]"));
    }

    if (auto* owner = graphWindowForHandle(objectId)) {
      if (owner->graphicsModel().containsLine(objectId)) {
        if (!owner->removeLine(objectId)) {
          return finalizeOutput(QString("Error: graphics handle not found: %1").arg(arg));
        }
      } else if (owner->graphicsModel().containsText(objectId)) {
        if (!owner->removeText(objectId)) {
          return finalizeOutput(QString("Error: graphics handle not found: %1").arg(arg));
        }
      } else {
        return finalizeOutput(QString("Error: graphics handle not found: %1").arg(arg));
      }
      if (!sourceVar.isEmpty()) {
        engine_.eval(QString("%1=[]").arg(sourceVar).toStdString());
      }
      return finalizeOutput(QStringLiteral("[]"));
    }

    return finalizeOutput(QString("Error: graphics handle not found: %1").arg(arg));
  }

  const QRegularExpressionMatch lineMatch = kLineCall.match(normalized);
  if (lineMatch.hasMatch()) {
    const QStringList args = splitTopLevelArgs(lineMatch.captured(1).trimmed());
    if (args.isEmpty() || args.size() > 3) {
      return finalizeOutput(QStringLiteral("Error: supported forms are line(x), line(x,y), line(h,x), and line(h,x,y)."));
    }

    SignalGraphWindow* targetWindow = nullptr;
    std::uint64_t targetAxesId = 0;
    int argIndex = 0;
    if (args.size() >= 2) {
      std::uint64_t maybeId = 0;
      if (resolveHandleId(args.front(), maybeId)) {
        if (auto* owner = graphicsManager_.findAxesOwner(maybeId)) {
          targetWindow = owner;
          targetAxesId = maybeId;
          argIndex = 1;
        } else if (auto* figure = graphicsManager_.findFigureById(maybeId)) {
          targetWindow = figure;
          if (const auto* currentAxes = figure->graphicsModel().currentAxes()) {
            targetAxesId = currentAxes->common.id;
          } else {
            targetAxesId = figure->addAxes({0.08, 0.18, 0.86, 0.72});
          }
          argIndex = 1;
        }
      }
    }

    QString xExpr;
    QString yExpr;
    if (args.size() - argIndex == 1) {
      yExpr = args[argIndex];
    } else if (args.size() - argIndex == 2) {
      xExpr = args[argIndex];
      yExpr = args[argIndex + 1];
    } else {
      return finalizeOutput(QStringLiteral("Error: supported forms are line(x), line(x,y), line(h,x), and line(h,x,y)."));
    }

    auto yVals = evaluateVectorExpr(yExpr);
    if (!yVals.has_value()) {
      return finalizeOutput(QString("Error: line data is not a numeric vector: %1").arg(yExpr));
    }

    QVector<double> xVals;
    if (xExpr.isEmpty()) {
      xVals.reserve(yVals->size());
      for (int i = 0; i < yVals->size(); ++i) {
        xVals.push_back(i + 1);
      }
    } else {
      auto maybeX = evaluateVectorExpr(xExpr);
      if (!maybeX.has_value()) {
        return finalizeOutput(QString("Error: line x data is not a numeric vector: %1").arg(xExpr));
      }
      if (maybeX->size() != yVals->size()) {
        return finalizeOutput(QStringLiteral("Error: x and y for line() must have the same length."));
      }
      xVals = *maybeX;
    }

    if (!targetWindow) {
      const auto emptyData = std::make_shared<const SignalData>();
      targetWindow = createSignalFigureWindow(graphicsManager_.nextUnnamedFigureTitle(), emptyData, false, QString(), false);
      if (const auto* currentAxes = targetWindow->graphicsModel().currentAxes()) {
        targetAxesId = currentAxes->common.id;
      } else {
        targetAxesId = targetWindow->addAxes({0.08, 0.18, 0.86, 0.72});
      }
    }

    const auto lineId = targetWindow->addLine(targetAxesId, xVals, *yVals);
    if (lineId == 0) {
      return finalizeOutput(QStringLiteral("Error: failed to create line object."));
    }
    focusWindow(targetWindow);
    graphicsManager_.markFocused(targetWindow);
    return finalizeHandleOutput({lineId}, graphicsHandleText(lineId));
  }

  const QRegularExpressionMatch textMatch = kTextCall.match(normalized);
  if (textMatch.hasMatch()) {
    const QStringList args = splitTopLevelArgs(textMatch.captured(1).trimmed());
    if (args.size() != 3 && args.size() != 4) {
      return finalizeOutput(QStringLiteral("Error: supported forms are text(x,y,\"text\") and text(h,x,y,\"text\")."));
    }

    SignalGraphWindow* targetWindow = nullptr;
    std::uint64_t parentId = 0;
    int argIndex = 0;
    if (args.size() == 4) {
      std::uint64_t maybeId = 0;
      if (!resolveHandleId(args[0], maybeId)) {
        return finalizeOutput(QString("Error: invalid text parent handle: %1").arg(args[0]));
      }
      if (auto* owner = graphicsManager_.findAxesOwner(maybeId)) {
        targetWindow = owner;
        parentId = maybeId;
      } else if (auto* figure = graphicsManager_.findFigureById(maybeId)) {
        targetWindow = figure;
        parentId = maybeId;
      } else {
        return finalizeOutput(QString("Error: figure/axes handle not found: %1").arg(args[0]));
      }
      argIndex = 1;
    }

    bool okX = false;
    bool okY = false;
    const double posX = args[argIndex].trimmed().toDouble(&okX);
    const double posY = args[argIndex + 1].trimmed().toDouble(&okY);
    if (!okX || !okY) {
      return finalizeOutput(QStringLiteral("Error: text position must be numeric."));
    }
    if (!isQuotedStringLiteral(args[argIndex + 2])) {
      return finalizeOutput(QStringLiteral("Error: text string must be quoted."));
    }
    const QString textValue = unquoteStringLiteral(args[argIndex + 2]);

    if (!targetWindow) {
      targetWindow = graphicsManager_.currentFigureWindow();
      if (!targetWindow) {
        targetWindow = createEmptyFigureWindow(graphicsManager_.nextUnnamedFigureTitle());
      }
      parentId = targetWindow->graphicsModel().figure().common.id;
    }

    const auto textId = targetWindow->addText(parentId, posX, posY, textValue);
    if (textId == 0) {
      return finalizeOutput(QStringLiteral("Error: failed to create text object."));
    }
    focusWindow(targetWindow);
    graphicsManager_.markFocused(targetWindow);
    return finalizeHandleOutput({textId}, graphicsHandleText(textId));
  }

  const QRegularExpressionMatch figureMatch = kFigureCall.match(normalized);
  if (!figureMatch.hasMatch()) {
    return false;
  }

  const QString arg = figureMatch.captured(1).trimmed();
  if (arg.isEmpty()) {
    auto* window = createEmptyFigureWindow(graphicsManager_.nextUnnamedFigureTitle());
    const std::uint64_t id = window ? window->graphicsModel().figure().common.id : 0;
    return finalizeHandleOutput(id == 0 ? std::vector<std::uint64_t>{} : std::vector<std::uint64_t>{id}, graphicsHandleText(id));
  }

  if (arg.startsWith('"') && arg.endsWith('"') && arg.size() >= 2) {
    const QString path = arg.mid(1, arg.size() - 2);
    if (path.isEmpty() || !variableSupportsSignalDisplay(path)) {
      return finalizeOutput(QString("Error: variable not plottable: %1").arg(path));
    }
    if (auto* existingScoped = findSignalGraphWindow(path, engine_.activeContext())) {
      focusWindow(existingScoped);
      graphicsManager_.markFocused(existingScoped);
      return finalizeHandleOutput({existingScoped->graphicsModel().figure().common.id},
                                  graphicsHandleText(existingScoped->graphicsModel().figure().common.id));
    }
    if (auto* existing = graphicsManager_.findNamedFigure(path)) {
      focusWindow(existing);
      graphicsManager_.markFocused(existing);
      return finalizeHandleOutput({existing->graphicsModel().figure().common.id},
                                  graphicsHandleText(existing->graphicsModel().figure().common.id));
    }
    return finalizeOutput(QStringLiteral("[]"));
  }

  std::array<double, 4> pos{};
  if (parseMatlabPosVector(arg, pos)) {
    return finalizeOutput(QStringLiteral("Error: figure([x y w h]) is obsolete; use h=figure(); h.pos=[x y w h]."));
  }

  std::uint64_t id = 0;
  if (resolveHandleId(arg, id)) {
    if (auto* existing = graphicsManager_.findFigureById(id)) {
      focusWindow(existing);
      graphicsManager_.markFocused(existing);
      return finalizeHandleOutput({existing->graphicsModel().figure().common.id},
                                  graphicsHandleText(existing->graphicsModel().figure().common.id));
    }
    return finalizeOutput(QString("Error: figure handle not found: %1").arg(arg));
  }

  return finalizeOutput(QString("Error: invalid figure argument: %1").arg(arg));
}

void MainWindow::onAsyncPollTick() {
  refreshStreamHandles();
  refreshPlaybackHandles();
  processRecordingSessions();
  const int changed = engine_.pollAsync();
  for (auto it = progressivePlots_.begin(); it != progressivePlots_.end();) {
    auto& link = it->second;
    const size_t ready = link.source->ready();
    if (link.window && ready != link.displayed) {
      auto data = std::make_shared<SignalData>();
      data->sampleRate = link.source->sampleRate;
      data->isAudio = data->sampleRate > 1;
      data->startTimeSec = link.source->startMs / 1000.0;
      const double* right = aux_progressive_right_samples(*link.source);
      data->channels.resize(right ? 2 : 1);
      for (size_t ch = 0; ch < data->channels.size(); ++ch) {
        const double* samples = ch == 0 ? link.source->samples() : right;
        data->channels[ch].samples.assign(samples, samples + ready);
        data->channels[ch].segments.push_back({0, static_cast<int>(ready)});
      }
      link.window->updateData(data);
      link.displayed = ready;
    }
    if (!link.window || (link.source->finished() && link.displayed == link.source->ready()))
      it = progressivePlots_.erase(it);
    else ++it;
  }
  if (changed <= 0) {
    return;
  }
  refreshVariables();
  reconcileScopedWindows();
}

void MainWindow::syncRecordCallbackGraphicsOutputs(std::uint64_t recordHandleId) {
  if (recordHandleId == 0) {
    return;
  }

  const auto vars = engine_.listVariables();
  for (const auto& var : vars) {
    if (isReservedUndoVariable(QString::fromStdString(var.name))) {
      continue;
    }
    if (var.typeTag != "HNDL") {
      continue;
    }
    const auto handleValue = engine_.getScalarValue(var.name);
    if (!handleValue.has_value()) {
      continue;
    }
    const auto roundedHandle = static_cast<long long>(std::llround(*handleValue));
    if (roundedHandle <= 0 || std::fabs(*handleValue - static_cast<double>(roundedHandle)) > 1e-9 ||
        static_cast<std::uint64_t>(roundedHandle) != recordHandleId) {
      continue;
    }

    const QString rootPath = QString::fromStdString(var.name);
    const auto members = engine_.listStructMembers(var.name);
    for (const auto& member : members) {
      if (member.typeTag != "HNDL") {
        continue;
      }
      const QString memberPath = QString("%1.%2").arg(rootPath, QString::fromStdString(member.name));
      const auto graphicsValue = engine_.getScalarValue(memberPath.toStdString());
      if (!graphicsValue.has_value()) {
        continue;
      }
      const auto roundedGraphics = static_cast<long long>(std::llround(*graphicsValue));
      if (roundedGraphics <= 0 || std::fabs(*graphicsValue - static_cast<double>(roundedGraphics)) > 1e-9) {
        continue;
      }
      const std::uint64_t graphicsHandleId = static_cast<std::uint64_t>(roundedGraphics);
      auto* owner = graphWindowForHandle(graphicsHandleId);
      if (!owner) {
        continue;
      }

      const auto xlim = engine_.getNumericVector(QString("%1.xlim").arg(memberPath).toStdString());
      if (xlim.has_value() && xlim->size() == 2) {
        owner->setAxesXLim(graphicsHandleId, {(*xlim)[0], (*xlim)[1]});
      }
      const auto ylim = engine_.getNumericVector(QString("%1.ylim").arg(memberPath).toStdString());
      if (ylim.has_value() && ylim->size() == 2) {
        owner->setAxesYLim(graphicsHandleId, {(*ylim)[0], (*ylim)[1]});
      }
    }
  }
}

void MainWindow::processRecordingSessions(RecordingSession* only) {
  bool anyUpdated = false;
  std::vector<std::uint64_t> failedSessions;
  QStringList callbackMessages;
  const bool previousSuppressWindowActivation = suppressWindowActivation_;
  suppressWindowActivation_ = true;

  for (auto& entry : recordingSessions_) {
    RecordingSession& session = entry.second;
    if (only && only != &session) {
      continue;
    }
    if (!session.callbackOpenDelivered && !session.callbackName.isEmpty()) {
      auxRecordCallbackPayload payload;
      payload.sample_rate = session.sampleRate;
      payload.num_channels = session.channelCount;
      payload.callback_index = 0;
      std::string output;
      if (!engine_.invokeRecordCallback(session.handleId, session.callbackName.toStdString(), payload, output)) {
        QString msg = QString("Error in recording callback %1: %2")
                          .arg(session.callbackName, QString::fromStdString(output).trimmed());
        callbackMessages.push_back(msg);
        failedSessions.push_back(session.handleId);
        continue;
      }
      engine_.attachRecordCallbackOutputsToHandle(session.handleId, session.handleId);
      syncRecordCallbackGraphicsOutputs(session.handleId);
      session.callbackOpenDelivered = true;
      session.callbackIndex = 0;
      if (!output.empty()) {
        callbackMessages.push_back(QString::fromStdString(output).trimmed());
      }
      anyUpdated = true;
    }

    if (!session.sink || session.captureBytesPerSample <= 0 || session.captureChannels <= 0 || session.sampleRate <= 0) {
      continue;
    }

    const QByteArray rawData = session.sink->snapshot();
    const qsizetype bytesPerFrame = static_cast<qsizetype>(session.captureBytesPerSample) * static_cast<qsizetype>(session.captureChannels);
    if (bytesPerFrame <= 0) {
      continue;
    }

    // A Qt input block can cross the requested endpoint before the monitor fires.
    const qsizetype availableFrames = rawData.size() / bytesPerFrame;
    const qsizetype completeBytes = bytesPerFrame * (session.inputLimit > 0
        ? std::min(availableFrames, session.inputLimit) : availableFrames);
    if (completeBytes == 0 || (completeBytes <= session.rawBytesConsumed && session.source)) {
      continue;
    }

    const char* base = rawData.constData() + session.rawBytesConsumed;
    const qsizetype newFrames = (completeBytes - session.rawBytesConsumed) / bytesPerFrame;
    session.capturedInterleaved.reserve(session.capturedInterleaved.size() +
                                        static_cast<size_t>(newFrames) * static_cast<size_t>(session.captureChannels));

    for (qsizetype frame = 0; frame < newFrames; ++frame) {
      const char* framePtr = base + frame * bytesPerFrame;
      for (int ch = 0; ch < session.captureChannels; ++ch) {
        const char* samplePtr = framePtr + ch * session.captureBytesPerSample;
        session.capturedInterleaved.push_back(
            decodeAudioSample(static_cast<QAudioFormat::SampleFormat>(session.captureSampleFormat), samplePtr));
      }
    }
    session.rawBytesConsumed = completeBytes;

    const qsizetype captureFrames =
        static_cast<qsizetype>(session.capturedInterleaved.size() / static_cast<size_t>(session.captureChannels));
    const bool fullDuration = session.inputLimit > 0 && captureFrames == session.inputLimit;
    const bool draining = fullDuration || !session.source;

    auto sourceSampleAt = [&](qsizetype frameIndex, int requestedChannel) -> double {
      frameIndex = std::clamp<qsizetype>(frameIndex, 0, captureFrames - 1);
      if (session.captureChannels == 1) {
        return session.capturedInterleaved[static_cast<size_t>(frameIndex)];
      }
      if (session.channelCount == 1) {
        const size_t baseIndex = static_cast<size_t>(frameIndex) * static_cast<size_t>(session.captureChannels);
        double sum = 0.0;
        for (int ch = 0; ch < session.captureChannels; ++ch) {
          sum += session.capturedInterleaved[baseIndex + static_cast<size_t>(ch)];
        }
        return sum / static_cast<double>(session.captureChannels);
      }
      const int srcCh = std::min(requestedChannel, session.captureChannels - 1);
      return session.capturedInterleaved[static_cast<size_t>(frameIndex) * static_cast<size_t>(session.captureChannels) +
                                         static_cast<size_t>(srcCh)];
    };

    const double ratio = static_cast<double>(session.captureSampleRate) / static_cast<double>(session.sampleRate);
    const qsizetype frameLimit = fullDuration ? session.outputLimit
        : static_cast<qsizetype>(std::llround(captureFrames / ratio));
    while (session.outputFramesProduced < frameLimit &&
           (!session.outputLimit || session.outputFramesProduced < session.outputLimit)) {
      const double srcPos = static_cast<double>(session.outputFramesProduced) * ratio;
      const qsizetype srcIndex0 = static_cast<qsizetype>(std::floor(srcPos));
      const qsizetype srcIndex1 = srcIndex0 + 1;
      if (!draining && srcIndex1 >= captureFrames && srcPos > srcIndex0) {
        break;
      }
      const double frac = srcPos - static_cast<double>(srcIndex0);
      for (int outCh = 0; outCh < session.channelCount; ++outCh) {
        const double s0 = sourceSampleAt(srcIndex0, outCh);
        const double s1 = sourceSampleAt(srcIndex1, outCh);
        session.pendingConvertedInterleaved.push_back(std::clamp(s0 + (s1 - s0) * frac, -1.0, 1.0));
      }
      ++session.outputFramesProduced;
    }

    const qsizetype blockFrames =
        std::max<qsizetype>(1, static_cast<qsizetype>(std::llround(session.blockMs * static_cast<double>(session.sampleRate) / 1000.0)));
    const qsizetype blockSamples = blockFrames * static_cast<qsizetype>(session.channelCount);
    while (static_cast<qsizetype>(session.pendingConvertedInterleaved.size()) >= blockSamples) {
      auto endIt = session.pendingConvertedInterleaved.begin() + blockSamples;
      session.readyBlocks.emplace_back(session.pendingConvertedInterleaved.begin(), endIt);
      session.pendingConvertedInterleaved.erase(session.pendingConvertedInterleaved.begin(), endIt);
    }

    const double durRecMs = 1000.0 * static_cast<double>(session.outputFramesProduced) / static_cast<double>(session.sampleRate);
    std::map<std::string, double> members;
    members["durRec"] = durRecMs;
    if (session.durationMs > 0.0) {
      members["durLeft"] = std::max(0.0, session.durationMs - durRecMs);
      members["prog"] = std::clamp(100.0 * durRecMs / session.durationMs, 0.0, 100.0);
    } else {
      members["durLeft"] = 0.0;
      members["prog"] = 0.0;
    }
    engine_.updateRuntimeHandleMembers(session.handleId, members);
    anyUpdated = true;

    while (!session.readyBlocks.empty()) {
      auxRecordCallbackPayload payload;
      payload.sample_rate = session.sampleRate;
      payload.num_channels = session.channelCount;
      payload.callback_index = session.callbackIndex + 1;
      payload.interleaved = std::move(session.readyBlocks.front());
      session.readyBlocks.erase(session.readyBlocks.begin());

      std::string output;
      if (!engine_.invokeRecordCallback(session.handleId, session.callbackName.toStdString(), payload, output)) {
        QString msg = QString("Error in recording callback %1: %2")
                          .arg(session.callbackName, QString::fromStdString(output).trimmed());
        callbackMessages.push_back(msg);
        failedSessions.push_back(session.handleId);
        break;
      }
      engine_.attachRecordCallbackOutputsToHandle(session.handleId, session.handleId);
      syncRecordCallbackGraphicsOutputs(session.handleId);
      session.callbackIndex = payload.callback_index;
      if (!output.empty()) {
        callbackMessages.push_back(QString::fromStdString(output).trimmed());
      }
      anyUpdated = true;
    }
  }

  // Normal stop drains audio and would invoke the failed callback again.
  for (std::uint64_t handleId : failedSessions) {
    finishRecordingSession(handleId, false);
    anyUpdated = true;
  }

  for (const QString& msg : callbackMessages) {
    if (!msg.trimmed().isEmpty()) {
      appendConsoleMessage(msg.trimmed());
    }
  }

  if (anyUpdated) {
    refreshVariables();
  }
  suppressWindowActivation_ = previousSuppressWindowActivation;
}

void MainWindow::updateCommandPrompt() {
  if (!commandBox_) {
    return;
  }

  QString prompt = "AUX> ";
  if (engine_.isPaused()) {
    const auto infoOpt = engine_.pauseInfo();
    if (infoOpt && infoOpt->line > 0) {
      const QString filename = QString::fromStdString(infoOpt->filename);
      const QString udfName = QFileInfo(filename).completeBaseName();
      const QString displayName = udfName.isEmpty() ? QFileInfo(filename).fileName() : udfName;
      if (!displayName.isEmpty()) {
        prompt = QString("%1:%2> ").arg(displayName).arg(infoOpt->line);
      }
    }
  }
  commandBox_->setPrompt(prompt);
}

QString MainWindow::selectedVarName() const {
  QTreeWidgetItem* item = nullptr;
  if (audioVariableBox_->hasFocus()) {
    item = audioVariableBox_->currentItem();
  } else if (nonAudioVariableBox_->hasFocus()) {
    item = nonAudioVariableBox_->currentItem();
  } else if (audioVariableBox_->currentItem()) {
    item = audioVariableBox_->currentItem();
  } else {
    item = nonAudioVariableBox_->currentItem();
  }
  if (!item) {
    return {};
  }
  return item->text(0);
}

QStringList MainWindow::selectedVarNames(QTreeWidget* box) const {
  QStringList names;
  if (!box) {
    return names;
  }

  const auto selectedItems = box->selectedItems();
  names.reserve(selectedItems.size());
  for (auto* item : selectedItems) {
    if (item) {
      names.push_back(item->text(0));
    }
  }
  names.removeDuplicates();
  return names;
}

void MainWindow::deleteVariablesFromBox(QTreeWidget* box) {
  const QStringList names = selectedVarNames(box);
  if (names.isEmpty()) {
    return;
  }

  ObjectUndoCheckpoint checkpoint = captureObjectUndoCheckpoint(QStringLiteral("delete variables"));
  if (!checkpoint.label.isEmpty()) {
    undoStack_.push_back(std::move(checkpoint));
    pruneObjectUndoStack();
    clearRedoObjectUndoStack();
  } else {
    statusBar()->showMessage("Object undo checkpoint could not be created.", 2500);
  }

  int deleted = 0;
  for (const QString& name : names) {
    if (engine_.deleteVar(name.toStdString())) {
      ++deleted;
    }
  }

  if (deleted > 0) {
    statusBar()->showMessage(QString("Deleted %1 variable%2").arg(deleted).arg(deleted == 1 ? "" : "s"), 2000);
  } else {
    statusBar()->showMessage("No variables deleted.", 2000);
  }
  refreshVariables();
  refreshDebugView();
  reconcileScopedWindows();
}

void MainWindow::showVariableContextMenu(QTreeWidget* box, const QPoint& pos) {
  if (!box) {
    return;
  }

  if (auto* item = box->itemAt(pos); item && !item->isSelected()) {
    box->setCurrentItem(item);
    item->setSelected(true);
  }

  QMenu menu(this);
  const QString actionText = QString("Delete Variable(s)\t%1").arg(variableDeleteShortcutText());
  auto* deleteAction = menu.addAction(actionText);
  deleteAction->setEnabled(!selectedVarNames(box).isEmpty());

  const QAction* chosen = menu.exec(box->viewport()->mapToGlobal(pos));
  if (chosen == deleteAction) {
    deleteVariablesFromBox(box);
  }
}

void MainWindow::refreshVariables() {
  const QString selected = selectedVarName();
  audioVariableBox_->clear();
  nonAudioVariableBox_->clear();

  const auto vars = engine_.listVariables();
  for (const auto& v : vars) {
    if (isReservedUndoVariable(QString::fromStdString(v.name))) {
      continue;
    }
    auto* box = v.isAudio ? audioVariableBox_ : nonAudioVariableBox_;
    auto* item = new QTreeWidgetItem(box);
    item->setText(0, QString::fromStdString(v.name));
    const QString infoText = truncateDisplayText(v.preview);
    const QString fullInfo = QString::fromStdString(v.preview);
    if (v.isAudio) {
      QString sizeText = QString::fromStdString(v.size);
      QString intervalsText = infoText;
      QString fullIntervalsText = fullInfo;
      QString durationsText;
      QString fullDurationsText;
      const auto signalData = engine_.getAudioLayout(v.name);
      if (signalData && signalData->isAudio && signalData->sampleRate > 0) {
        if (!signalData->channels.empty() && allChannelTimelinesMatch(*signalData)) {
          qint64 length = 0;
          for (const auto& seg : signalData->channels.front().segments) {
            length = std::max(length, static_cast<qint64>(seg.startSample) + seg.length);
          }
          sizeText = QString::number(length);
        }
        fullIntervalsText = audioIntervalsText(*signalData);
        intervalsText = truncateDisplayText(fullIntervalsText);
        durationsText = audioDurationsText(*signalData);
        fullDurationsText = durationsText;
        durationsText = truncateDisplayText(fullDurationsText);
      }
      item->setText(AudioColumnChannels, QString::number(v.channels));
      item->setText(AudioColumnRms, QString::fromStdString(v.rms));
      item->setText(AudioColumnSize, sizeText);
      item->setText(AudioColumnIntervals, intervalsText);
      item->setToolTip(AudioColumnIntervals, fullIntervalsText);
      item->setText(AudioColumnDurations, durationsText);
      item->setToolTip(AudioColumnDurations, fullDurationsText);
    } else {
      item->setText(1, QString::fromStdString(v.typeTag));
      item->setText(2, QString::fromStdString(v.size));
      item->setText(3, infoText);
      item->setToolTip(3, fullInfo);
    }

    if (selected == item->text(0)) {
      box->setCurrentItem(item);
    }
  }
}

void MainWindow::refreshDebugView() {
  const bool paused = engine_.isPaused();
  updateCommandPrompt();
  debugWindow_->setPaused(paused);
  if (toggleBreakpointAction_) toggleBreakpointAction_->setEnabled(!currentUdfName_.isEmpty());
  if (debugContinueAction_) debugContinueAction_->setEnabled(paused);
  if (debugStepOverAction_) debugStepOverAction_->setEnabled(paused);
  if (debugStepInAction_) debugStepInAction_->setEnabled(paused);
  if (debugStepOutAction_) debugStepOutAction_->setEnabled(paused);
  if (debugAbortAction_) debugAbortAction_->setEnabled(paused);

  if (paused) {
    // While paused in UDF debugging, always reflect active child workspace variables.
    refreshVariables();
    auto infoOpt = engine_.pauseInfo();
    if (infoOpt) {
      toggleDebugWindowVisible(true);
      const QString pauseFile = QString::fromStdString(infoOpt->filename);
      const QString pauseUdf = QFileInfo(pauseFile).completeBaseName();
      debugWindow_->setPauseLocation(pauseFile, infoOpt->line);
      if (!pauseUdf.isEmpty()) {
        const auto bps = engine_.getBreakpoints(pauseUdf.toStdString());
        QSet<int> qbps;
        for (int line : bps) {
          qbps.insert(line);
        }
        debugWindow_->setBreakpointsForFile(pauseFile, qbps);
      }
    }
  }
}

QString MainWindow::activeDebugFilePath() const {
  if (!debugWindow_) {
    return {};
  }
  return debugWindow_->currentFilePath();
}

QString MainWindow::activeDebugUdfName() const {
  const QString filePath = activeDebugFilePath();
  if (!filePath.isEmpty()) {
    const QString base = QFileInfo(filePath).completeBaseName();
    if (!base.isEmpty()) {
      return base;
    }
  }
  return currentUdfName_;
}

void MainWindow::addHistory(const QString& cmd) {
  if (cmd.trimmed().isEmpty()) {
    return;
  }

  for (int i = historyBox_->count() - 1; i >= 0; --i) {
    auto* latestItem = historyBox_->item(i);
    if (!latestItem || isHistoryCommentItem(latestItem)) {
      continue;
    }
    if (historyItemCommand(latestItem) == cmd) {
      int count = latestItem->data(kHistoryCountRole).toInt();
      if (count <= 0) {
        count = 1;
      }
      latestItem->setData(kHistoryCountRole, count + 1);
      updateHistoryItemDisplay(latestItem);
      historyBox_->setCurrentItem(latestItem);
      historyBox_->scrollToItem(latestItem);
      return;
    }
    break;
  }

  auto* item = new QListWidgetItem(historyBox_);
  item->setData(kHistoryCommandRole, cmd);
  item->setData(kHistoryCountRole, 1);
  item->setData(kHistoryIsCommentRole, false);
  updateHistoryItemDisplay(item);
  historyBox_->setCurrentItem(item);
  historyBox_->scrollToBottom();
}

void MainWindow::addHistoryComment(const QString& text) {
  if (text.trimmed().isEmpty()) {
    return;
  }
  auto* item = new QListWidgetItem(historyBox_);
  item->setData(kHistoryCommandRole, QString());
  item->setData(kHistoryCountRole, 0);
  item->setData(kHistoryIsCommentRole, true);
  item->setText(text);
  historyBox_->setCurrentItem(item);
  historyBox_->scrollToBottom();
}

void MainWindow::updateHistoryItemDisplay(QListWidgetItem* item) const {
  if (!item) {
    return;
  }
  if (isHistoryCommentItem(item)) {
    return;
  }

  const QString cmd = historyItemCommand(item);
  int count = item->data(kHistoryCountRole).toInt();
  if (count <= 0) {
    count = 1;
    item->setData(kHistoryCountRole, count);
  }

  QString display = cmd;
  if (count > 1) {
    display += QString("   (%1x)").arg(count);
  }
  item->setText(display);
  item->setToolTip(display);
}

bool MainWindow::isHistoryCommentItem(const QListWidgetItem* item) const {
  if (!item) {
    return false;
  }
  if (item->data(kHistoryIsCommentRole).isValid()) {
    return item->data(kHistoryIsCommentRole).toBool();
  }
  return item->text().trimmed().startsWith("//");
}

QString MainWindow::historyItemCommand(const QListWidgetItem* item) const {
  if (!item || isHistoryCommentItem(item)) {
    return {};
  }
  if (item->data(kHistoryCommandRole).isValid()) {
    return item->data(kHistoryCommandRole).toString();
  }
  return item->text();
}

QVector<int> MainWindow::historyCommandRows() const {
  QVector<int> rows;
  rows.reserve(historyBox_->count());
  for (int i = 0; i < historyBox_->count(); ++i) {
    const auto* item = historyBox_->item(i);
    if (!item || isHistoryCommentItem(item)) {
      continue;
    }
    if (historyItemCommand(item).trimmed().isEmpty()) {
      continue;
    }
    rows.push_back(i);
  }
  return rows;
}

void MainWindow::addHistorySessionBanner() {
  addHistoryComment(makeSessionBannerText());
  historyBox_->scrollToBottom();
}

void MainWindow::loadHistory() {
  QFile f(historyFilePath());
  if (!f.open(QIODevice::ReadOnly | QIODevice::Text)) {
    addHistorySessionBanner();
    return;
  }
  QTextStream in(&f);
  while (!in.atEnd()) {
    const QString line = in.readLine();
    if (line.startsWith("#H\t")) {
      const QString payload = line.mid(3);
      const int tabPos = payload.indexOf('\t');
      if (tabPos <= 0) {
        continue;
      }
      bool ok = false;
      const int count = payload.left(tabPos).toInt(&ok);
      const QString cmd = payload.mid(tabPos + 1);
      if (!ok || cmd.trimmed().isEmpty()) {
        continue;
      }
      auto* item = new QListWidgetItem(historyBox_);
      item->setData(kHistoryCommandRole, cmd);
      item->setData(kHistoryCountRole, std::max(1, count));
      item->setData(kHistoryIsCommentRole, false);
      updateHistoryItemDisplay(item);
      continue;
    }
    if (line.startsWith("#C\t")) {
      addHistoryComment(line.mid(3));
      continue;
    }
    if (line.trimmed().isEmpty()) {
      continue;
    }
    if (line.trimmed().startsWith("//")) {
      addHistoryComment(line);
      continue;
    }
    auto* item = new QListWidgetItem(historyBox_);
    item->setData(kHistoryCommandRole, line);
    item->setData(kHistoryCountRole, 1);
    item->setData(kHistoryIsCommentRole, false);
    updateHistoryItemDisplay(item);
  }
  addHistorySessionBanner();
  historyBox_->scrollToBottom();
}

void MainWindow::saveHistory() const {
  QFile f(historyFilePath());
  if (!f.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
    return;
  }
  QTextStream out(&f);
  for (int i = 0; i < historyBox_->count(); ++i) {
    const QListWidgetItem* item = historyBox_->item(i);
    if (item) {
      if (isHistoryCommentItem(item)) {
        out << "#C\t" << item->text() << '\n';
      } else {
        const QString cmd = historyItemCommand(item);
        if (cmd.trimmed().isEmpty()) {
          continue;
        }
        int count = item->data(kHistoryCountRole).toInt();
        if (count <= 0) {
          count = 1;
        }
        out << "#H\t" << count << '\t' << cmd << '\n';
      }
    }
  }
}

void MainWindow::exportHistoryAsPlainText() {
  const QString defaultName =
      QString("auxlab2-history-%1.txt").arg(QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss"));
  QString baseDir = QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation);
  if (baseDir.isEmpty()) {
    baseDir = QDir::homePath();
  }
  const QString suggestedPath = QDir(baseDir).filePath(defaultName);
  const QString targetPath = QFileDialog::getSaveFileName(
      this,
      "Export History as Plain Text",
      suggestedPath,
      "Text Files (*.txt);;All Files (*)");
  if (targetPath.isEmpty()) {
    return;
  }

  QFile outFile(targetPath);
  if (!outFile.open(QIODevice::WriteOnly | QIODevice::Text | QIODevice::Truncate)) {
    QMessageBox::warning(this, "Export History", QString("Failed to write file:\n%1").arg(targetPath));
    return;
  }

  QTextStream out(&outFile);
  for (int i = 0; i < historyBox_->count(); ++i) {
    const QListWidgetItem* item = historyBox_->item(i);
    if (!item) {
      continue;
    }

    if (isHistoryCommentItem(item)) {
      out << item->text() << '\n';
      continue;
    }

    const QString cmd = historyItemCommand(item);
    if (cmd.trimmed().isEmpty()) {
      continue;
    }

    int count = item->data(kHistoryCountRole).toInt();
    if (count <= 0) {
      count = 1;
    }
    for (int repeat = 0; repeat < count; ++repeat) {
      out << cmd << '\n';
    }
  }

  outFile.close();
  statusBar()->showMessage(QString("History exported to %1").arg(targetPath), 4000);
}

void MainWindow::injectCommandFromHistory(const QString& cmd, bool execute) {
  commandBox_->setCurrentCommand(cmd);
  historyNavIndex_ = -1;
  historyDraft_.clear();
  reverseSearchActive_ = false;
  reverseSearchTerm_.clear();
  reverseSearchIndex_ = -1;
  if (execute) {
    commandBox_->submitCurrentCommand();
  }
  commandBox_->setFocus();
}

void MainWindow::navigateHistoryFromCommand(int delta) {
  const QVector<int> commandRows = historyCommandRows();
  const int n = commandRows.size();
  if (n <= 0 || delta == 0) {
    return;
  }

  reverseSearchActive_ = false;
  reverseSearchTerm_.clear();
  reverseSearchIndex_ = -1;

  if (historyNavIndex_ == -1) {
    historyDraft_ = commandBox_->currentCommand();
    historyNavIndex_ = n;
  }

  int next = historyNavIndex_ + delta;
  next = std::clamp(next, 0, n);

  if (next == n) {
    historyNavIndex_ = -1;
    historyBox_->clearSelection();
    commandBox_->setCurrentCommand(historyDraft_);
    return;
  }

  historyNavIndex_ = next;
  const int row = commandRows[historyNavIndex_];
  auto* item = historyBox_->item(row);
  if (!item) {
    return;
  }
  historyBox_->setCurrentRow(row);
  commandBox_->setCurrentCommand(historyItemCommand(item));
}

void MainWindow::reverseSearchFromCommand() {
  const QVector<int> commandRows = historyCommandRows();
  const int n = commandRows.size();
  if (n <= 0) {
    return;
  }

  const QString currentInput = commandBox_->currentCommand().trimmed();
  if (reverseSearchActive_ && reverseSearchIndex_ >= 0 && reverseSearchIndex_ < n) {
    auto* curItem = historyBox_->item(commandRows[reverseSearchIndex_]);
    if (curItem && historyItemCommand(curItem) != commandBox_->currentCommand()) {
      reverseSearchActive_ = false;
      reverseSearchTerm_.clear();
      reverseSearchIndex_ = -1;
    }
  }

  if (!reverseSearchActive_) {
    reverseSearchActive_ = true;
    reverseSearchTerm_ = currentInput;
    reverseSearchIndex_ = n;
  }

  int found = -1;
  for (int i = reverseSearchIndex_ - 1; i >= 0; --i) {
    auto* item = historyBox_->item(commandRows[i]);
    if (!item) {
      continue;
    }
    const QString cmd = historyItemCommand(item);
    if (reverseSearchTerm_.isEmpty() || cmd.contains(reverseSearchTerm_, Qt::CaseInsensitive)) {
      found = i;
      break;
    }
  }

  if (found < 0) {
    statusBar()->showMessage(QString("reverse-i-search: no earlier match for \"%1\"").arg(reverseSearchTerm_), 2000);
    return;
  }

  reverseSearchIndex_ = found;
  historyNavIndex_ = found;
  const int row = commandRows[found];
  historyBox_->setCurrentRow(row);
  const QString match = historyItemCommand(historyBox_->item(row));
  commandBox_->setCurrentCommand(match);
  statusBar()->showMessage(QString("reverse-i-search \"%1\": %2").arg(reverseSearchTerm_, match), 2500);
}

void MainWindow::openSignalGraphForSelected() {
  const QString var = selectedVarName();
  openSignalGraphForPath(var);
}

void MainWindow::focusSignalGraphForSelected() {
  const QString var = selectedVarName();
  if (var.isEmpty()) {
    return;
  }
  // Refresh the graph data on repeated Enter presses so existing variable
  // windows pick up changes such as complex real/imag remapping.
  openSignalGraphForPath(var);
}

void MainWindow::openSignalTableForSelected() {
  const QString var = selectedVarName();
  openPathDetail(var);
}

void MainWindow::playSelectedAudioFromVarBox() {
  const QString var = selectedVarName();
  playAudioForPath(var);
}

void MainWindow::openSignalGraphForPath(const QString& path) {
  if (path.isEmpty() || !variableSupportsSignalDisplay(path)) {
    return;
  }
  auto sig = engine_.getSignalData(path.toStdString());
  if (!sig) {
    return;
  }
  SignalDataPtr graphData = graphSignalDataForDisplay(sig);

  const auto currentScope = engine_.activeContext();
  if (auto* existing = findSignalGraphWindow(path, currentScope)) {
    existing->updateData(graphData);
    focusWindow(existing);
    graphicsManager_.markFocused(existing);
    return;
  }

  SignalGraphWindow::CreationOptions options;
  options.title = path;
  options.namedPlot = true;
  options.sourcePath = path;

  auto* w = new SignalGraphWindow(
      path, graphData, options, nullptr,
      [this, path](int viewStart, int viewLen, std::optional<double> unclampedFloorDb) {
        return engine_.getSignalFftPowerDb(path.toStdString(), viewStart, viewLen, unclampedFloorDb);
      });
  w->setAttribute(Qt::WA_DeleteOnClose, true);
  trackWindow(path, w, WindowKind::Graph);
  focusWindow(w);
  graphicsManager_.markFocused(w);
}

SignalGraphWindow* MainWindow::createEmptyFigureWindow(const QString& title, const QRect& geometry) {
  const auto emptyData = std::make_shared<const SignalData>();
  SignalGraphWindow::CreationOptions options;
  options.title = title;
  options.namedPlot = false;

  auto* w = new SignalGraphWindow(title, emptyData, options);
  w->setAttribute(Qt::WA_DeleteOnClose, true);
  if (geometry.isValid()) {
    w->setGeometry(geometry);
  }
  trackWindow(title, w, WindowKind::Graph, false);
  focusWindow(w);
  graphicsManager_.markFocused(w);
  return w;
}

SignalGraphWindow* MainWindow::createSignalFigureWindow(const QString& title,
                                                       const SignalDataPtr& data,
                                                       bool namedPlot,
                                                       const QString& sourcePath,
                                                       bool variableBacked) {
  SignalGraphWindow::CreationOptions options;
  options.title = title;
  options.namedPlot = namedPlot;
  options.sourcePath = sourcePath;

  const QString trackName = variableBacked && !sourcePath.isEmpty() ? sourcePath : title;
  auto* w = new SignalGraphWindow(
      trackName,
      data,
      options,
      nullptr,
      [this, sourcePath, variableBacked, trackName](int viewStart, int viewLen, std::optional<double> unclampedFloorDb) {
        const QString fftSource = variableBacked && !sourcePath.isEmpty() ? sourcePath : trackName;
        return engine_.getSignalFftPowerDb(fftSource.toStdString(), viewStart, viewLen, unclampedFloorDb);
      });
  w->setAttribute(Qt::WA_DeleteOnClose, true);
  trackWindow(trackName, w, WindowKind::Graph, variableBacked);
  focusWindow(w);
  graphicsManager_.markFocused(w);
  return w;
}

void MainWindow::openPathDetail(const QString& path) {
  if (path.isEmpty()) {
    return;
  }

  if (openGraphicsPathDetail(path)) {
    return;
  }

  if (variableIsStruct(path)) {
    openStructMembersForPath(path);
    return;
  }
  if (variableIsCell(path)) {
    openCellMembersForPath(path);
    return;
  }

  if (variableIsString(path)) {
    auto text = engine_.getStringValue(path.toStdString());
    if (!text) {
      return;
    }
    auto* w = new TextObjectWindow(path, QString::fromStdString(*text));
    w->setAttribute(Qt::WA_DeleteOnClose, true);
    trackWindow(path, w, WindowKind::Text);
    w->show();
    return;
  }

  if (variableIsBinary(path)) {
    auto binary = engine_.getBinaryData(path.toStdString());
    if (!binary) {
      return;
    }

    QByteArray data;
    data.resize(static_cast<int>(binary->bytes.size()));
    if (!binary->bytes.empty()) {
      std::memcpy(data.data(), binary->bytes.data(), binary->bytes.size());
    }

    auto* w = new BinaryObjectWindow(path, data);
    w->setAttribute(Qt::WA_DeleteOnClose, true);
    trackWindow(path, w, WindowKind::Text);
    w->show();
    return;
  }

  if (!variableSupportsSignalDisplay(path)) {
    return;
  }

  auto sig = engine_.getSignalData(path.toStdString());
  if (!sig) {
    return;
  }

  const auto cfg = engine_.runtimeSettings();
  auto* w = new SignalTableWindow(path, *sig, cfg.displayLimitX, cfg.displayLimitY);
  w->setAttribute(Qt::WA_DeleteOnClose, true);
  trackWindow(path, w, WindowKind::Table);
  w->show();
}

void MainWindow::openPathDetailDeferred(const QString& path) {
  if (path.isEmpty()) {
    return;
  }
  const QString stablePath = path;
  QTimer::singleShot(0, this, [this, stablePath]() { openPathDetail(stablePath); });
}

bool MainWindow::openGraphicsPathDetail(const QString& path) {
  if (path.isEmpty()) {
    return false;
  }

  if (const auto ids = graphicsHandlePathIds(path); ids.has_value()) {
    if (ids->empty()) {
      auto* w = new TextObjectWindow(path, QStringLiteral("[]"));
      w->setAttribute(Qt::WA_DeleteOnClose, true);
      trackWindow(path, w, WindowKind::Text);
      w->show();
      return true;
    }

    if (ids->size() == 1) {
      auto members = graphicsHandleMembersForId(ids->front());
      auto* w = new StructMembersWindow(path, members);
      w->setAttribute(Qt::WA_DeleteOnClose, true);
      connect(w, &StructMembersWindow::requestOpenGraph, this, &MainWindow::openSignalGraphForPath);
      connect(w, &StructMembersWindow::requestPlayAudio, this, &MainWindow::playAudioForPath);
      connect(w, &StructMembersWindow::requestOpenDetail, this, &MainWindow::openPathDetailDeferred);
      trackWindow(path, w, WindowKind::Text);
      w->show();
      return true;
    }

    auto* w = new CellMembersWindow(path, graphicsHandleArrayMembers(*ids));
    w->setAttribute(Qt::WA_DeleteOnClose, true);
    connect(w, &CellMembersWindow::requestOpenGraph, this, &MainWindow::openSignalGraphForPath);
    connect(w, &CellMembersWindow::requestPlayAudio, this, &MainWindow::playAudioForPath);
    connect(w, &CellMembersWindow::requestOpenDetail, this, &MainWindow::openPathDetailDeferred);
    trackWindow(path, w, WindowKind::Text);
    w->show();
    return true;
  }

  const int dot = path.lastIndexOf('.');
  if (dot <= 0) {
    return false;
  }

  const QString root = path.left(dot);
  const QString prop = path.mid(dot + 1);
  const auto rootIds = graphicsHandlePathIds(root);
  if (!rootIds.has_value() || rootIds->size() != 1) {
    return false;
  }
  const QString value = graphicsHandleProperty(rootIds->front(), prop);

  if (const auto numeric = signalDataFromNumericDisplay(value); numeric.has_value()) {
    const auto cfg = engine_.runtimeSettings();
    auto* w = new SignalTableWindow(path, *numeric, cfg.displayLimitX, cfg.displayLimitY);
    w->setAttribute(Qt::WA_DeleteOnClose, true);
    trackWindow(path, w, WindowKind::Table);
    w->show();
    return true;
  }

  auto* w = new TextObjectWindow(path, value);
  w->setAttribute(Qt::WA_DeleteOnClose, true);
  trackWindow(path, w, WindowKind::Text);
  w->show();
  return true;
}

void MainWindow::playAudioForPath(const QString& path) {
  if (path.isEmpty() || !variableIsAudio(path)) {
    return;
  }

  auto sig = engine_.getSignalData(path.toStdString());
  if (!sig || !sig->isAudio || sig->channels.empty()) {
    return;
  }

  if (varAudioSink_) {
    if (varAudioSink_->state() == QAudio::ActiveState) {
      varAudioSink_->suspend();
      return;
    }
    if (varAudioSink_->state() == QAudio::SuspendedState) {
      varAudioSink_->resume();
      return;
    }
    varAudioSink_->stop();
    delete varAudioSink_;
    varAudioSink_ = nullptr;
  }

  if (varAudioBuffer_) {
    varAudioBuffer_->close();
    delete varAudioBuffer_;
    varAudioBuffer_ = nullptr;
  }

  QAudioFormat fmt;
  const int sampleRate = sig->sampleRate > 0 ? sig->sampleRate : 22050;
  int chCount = 0;
  int totalFrames = 0;
  varPcmData_ = buildAudioPcm16(*sig, chCount, totalFrames);
  fmt.setSampleRate(sampleRate);
  fmt.setChannelCount(chCount);
  fmt.setSampleFormat(QAudioFormat::Int16);

  varAudioBuffer_ = new QBuffer(this);
  varAudioBuffer_->setData(varPcmData_);
  varAudioBuffer_->open(QIODevice::ReadOnly);

  varAudioSink_ = new QAudioSink(fmt, this);
  varAudioSink_->start(varAudioBuffer_);
}

bool MainWindow::startStreamPlayback(std::uint64_t handleId, const std::string& source, std::string& err) {
  const QString path = QString::fromStdString(source);
  QUrl url;
  if (path.contains(QStringLiteral("://"))) {
    url = QUrl(path, QUrl::StrictMode);
    if (!url.isValid() || (url.scheme() != "https" && url.scheme() != "http") || url.host().isEmpty()) {
      err = "streamplay() requires a local file path or a valid HTTP(S) URL.";
      return false;
    }
  } else {
    const QFileInfo file(path);
    if (!file.isFile() || !file.isReadable()) {
      err = "Cannot open audio file: " + source;
      return false;
    }
    url = QUrl::fromLocalFile(file.absoluteFilePath());
  }

  auto* player = new QMediaPlayer(this);
  if (!player->isAvailable()) {
    delete player;
    err = "No streaming media backend is available.";
    return false;
  }
  player->setAudioOutput(new QAudioOutput(player));
  streamPlayers_.emplace(handleId, player);
  player->setSource(url);
  player->play();
  return true;
}

void MainWindow::refreshStreamHandles() {
  if (streamPlayers_.empty()) return;
  for (auto it = streamPlayers_.begin(); it != streamPlayers_.end();) {
    auto* player = it->second;
    const bool ended = player->mediaStatus() == QMediaPlayer::EndOfMedia;
    const bool failed = player->error() != QMediaPlayer::NoError || player->mediaStatus() == QMediaPlayer::InvalidMedia;
    const double duration = player->duration();
    const double left = ended ? 0.0 : std::max(0.0, duration - player->position());
    const double percent = ended ? 100.0 : duration > 0 ? 100.0 * (duration-left) / duration : 0.0;
    engine_.updateRuntimeHandleMembers(it->first, {{"dur", duration}, {"durLeft", left}, {"prog", percent},
        {"active", ended || failed ? 0.0 : 1.0},
        {"paused", player->playbackState() == QMediaPlayer::PausedState ? 1.0 : 0.0}});
    if (ended || failed) {
      if (failed) commandBox_->appendAsyncOutput("streamplay(): " + player->errorString());
      it = streamPlayers_.erase(it);
      player->deleteLater();
      refreshVariables();
    } else {
      ++it;
    }
  }
  emit runtimeHandleMembersChanged();
}

bool MainWindow::startPlaybackHandle(std::uint64_t handleId,
                                     AuxObj obj,
                                     int repeatCount,
                                     bool reuseExistingHandle,
                                     std::string& err, const auxPlaybackCallbackSpec* callback,
                                     int deviceId) {
  if (!obj || repeatCount < 1) {
    err = "play() requires an audio object and a positive repeat count.";
    return false;
  }

  QAudioDevice output;
  if (!reuseExistingHandle) {
    const auto outputs = audioDevices(QAudioDevice::Output);
    if (outputs.isEmpty()) {
      err = "No audio output devices are available.";
      return false;
    }
    if (deviceId < 0 || deviceId >= outputs.size()) {
      err = "Requested audio output device is out of range. Use #audiooutputs to list current IDs.";
      return false;
    }
    output = outputs[deviceId];
  }

  const auto stream = aux_progressive_audio(obj);
  const auto sig = stream ? nullptr : buildSignalDataFromAuxObj(obj, 22050);
  if (stream ? stream->sampleRate <= 1 : (!sig || !sig->isAudio || sig->channels.empty())) {
    err = "play() requires an audio object.";
    return false;
  }

  if (varAudioSink_) {
    varAudioSink_->disconnect(this);
    varAudioSink_->reset();
    varAudioSink_->stop();
    delete varAudioSink_;
    varAudioSink_ = nullptr;
  }
  if (varAudioBuffer_) {
    varAudioBuffer_->close();
    delete varAudioBuffer_;
    varAudioBuffer_ = nullptr;
  }
  varPcmData_.clear();

  const int sampleRate = stream ? stream->sampleRate : sig->sampleRate;
  int channelCount = 1;
  int onePassFrames = 0;
  QByteArray onePassPcm;
  if (stream) {
    channelCount = aux_progressive_right_samples(*stream) ? 2 : 1;
    const double lead = std::max(0.0, std::round(stream->startMs * sampleRate / 1000.0));
    if ((lead + stream->totalFrames) * repeatCount > std::numeric_limits<int>::max()) {
      err = "Playback duration exceeds the supported frame count.";
      return false;
    }
    onePassFrames = static_cast<int>(lead + stream->totalFrames);
  } else {
    onePassPcm = buildAudioPcm16(*sig, channelCount, onePassFrames);
  }
  if (onePassFrames <= 0 || channelCount <= 0) {
    err = "play() received empty audio.";
    return false;
  }
  if (onePassFrames > std::numeric_limits<int>::max() / repeatCount) {
    err = "Playback duration exceeds the supported frame count.";
    return false;
  }
  const double onePassDurationMs = 1000.0 * onePassFrames / sampleRate;
  QByteArray repeatedPcm;
  if (!stream) {
    repeatedPcm.reserve(onePassPcm.size() * repeatCount);
    for (int i = 0; i < repeatCount; ++i) repeatedPcm += onePassPcm;
  }
  auto it = playbackSessions_.find(handleId);
  if (reuseExistingHandle) {
    if (it == playbackSessions_.end()) {
      err = "Invalid or inactive playback handle.";
      return false;
    }
    PlaybackSession& session = it->second;
    if (session.callback) {
      err = "Cannot queue audio on a callback playback handle.";
      return false;
    }
    if (stream || dynamic_cast<ProgressivePlaybackDevice*>(session.buffer)) {
      err = "Queueing another signal on progressive playback is unsupported.";
      return false;
    }
    if ((!session.paused && (!session.sink || !session.buffer ||
         session.sink->state() == QAudio::IdleState || session.sink->state() == QAudio::StoppedState)) ||
        session.sampleRate != sampleRate || session.channelCount != channelCount) {
      err = "Queued playback must match the active playback format.";
      return false;
    }
    session.pcmData += repeatedPcm;
    if (session.buffer) {
      static_cast<QBuffer*>(session.buffer)->buffer().append(repeatedPcm);
    }
    int cumulativeEnd = session.segmentEndFrames.empty() ? 0 : session.segmentEndFrames.back();
    for (int i = 0; i < repeatCount; ++i) {
      cumulativeEnd += onePassFrames;
      session.segmentEndFrames.push_back(cumulativeEnd);
    }
    session.totalFrames += onePassFrames * repeatCount;
    session.durationMs += onePassDurationMs * repeatCount;
    engine_.updateRuntimeHandleMembers(handleId,
                                       {{"dur", session.durationMs},
                                        {"repeat_left", static_cast<double>(std::max(0, static_cast<int>(session.segmentEndFrames.size()) - 1))}});
    refreshVariables();
    return true;
  }

  for (auto& entry : playbackSessions_) {
    PlaybackSession& existing = entry.second;
    updatePlaybackStats(existing);
    engine_.updateRuntimeHandleMembers(existing.handleId, {{"repeat_left", 0.0}, {"prog", 100.0}, {"active", 0.0}, {"paused", 0.0}});
    if (existing.buffer) {
      existing.buffer->close();
    }
    if (existing.sink) {
      existing.sink->disconnect(this);
      existing.sink->reset();
      existing.sink->stop();
      existing.sink->deleteLater();
      existing.sink = nullptr;
    }
    if (existing.buffer) {
      existing.buffer->deleteLater();
      existing.buffer = nullptr;
    }
  }
  playbackSessions_.clear();

  PlaybackSession session;
  session.output = output;
  session.handleId = handleId;
  session.sampleRate = sampleRate;
  session.channelCount = channelCount;
  session.repeatCount = repeatCount;
  session.durationMs = onePassDurationMs * repeatCount;
  session.totalFrames = onePassFrames * repeatCount;
  session.pcmData = std::move(repeatedPcm);
  int cumulativeEnd = 0;
  for (int i = 0; i < repeatCount; ++i) {
    cumulativeEnd += onePassFrames;
    session.segmentEndFrames.push_back(cumulativeEnd);
  }

  if (stream) {
    auto* reader = new ProgressivePlaybackDevice(stream, repeatCount, this);
    session.buffer = reader;
    session.totalFrames = reader->totalFrames();
    session.durationMs = 1000.0 * session.totalFrames / sampleRate;
    session.segmentEndFrames.clear();
    for (int i = 1; i <= repeatCount; ++i) session.segmentEndFrames.push_back(i * reader->passFrames());
    session.pcmData.clear();
  } else {
    auto* buffer = new QBuffer(this);
    buffer->setData(session.pcmData);
    buffer->open(QIODevice::ReadOnly);
    session.buffer = buffer;
  }

  if (callback) {
    session.callback = std::make_shared<PlaybackCallback>();
    session.callback->spec = *callback;
    auto* timer = new QTimer(session.buffer);
    timer->setTimerType(Qt::PreciseTimer);
    timer->setInterval(callback->interval_ms);
    connect(timer, &QTimer::timeout, this, [this, handleId] { playbackTick(handleId); });
    session.callback->timer = timer;
  }
  playbackSessions_[handleId] = std::move(session);
  if (callback) {
    // Run setup after play() returns and the caller has bound the handle.
    QTimer::singleShot(0, this, [this, handleId] { playbackTick(handleId); });
  } else if (stream) {
    // Bind the handle before opening the hardware. The first Core Audio
    // device open can take appreciably longer than a normal buffer pull.
    QTimer::singleShot(0, this, [this, handleId] {
      auto it = playbackSessions_.find(handleId);
      if (it == playbackSessions_.end() || it->second.paused || it->second.sink) return;
      openPlaybackSink(it->second);
      refreshPlaybackHandles();
    });
  } else {
    openPlaybackSink(playbackSessions_.at(handleId));
  }
  engine_.updateRuntimeHandleMembers(handleId,
                                     {{"fs", static_cast<double>(playbackSessions_[handleId].sampleRate)},
                                      {"dur", playbackSessions_[handleId].durationMs},
                                      {"repeat_left", static_cast<double>(std::max(0, static_cast<int>(playbackSessions_[handleId].segmentEndFrames.size()) - 1))},
                                      {"prog", 0.0}});
  return true;
}

bool MainWindow::deliverPlaybackCallback(const PlaybackSession& session, int position, bool done) {
  const auto cb = session.callback;
  const auto id = session.handleId;
  auxPlaybackCallbackPayload input;
  input.sample_rate = session.sampleRate;
  input.num_channels = session.channelCount;
  input.callback_index = cb->index++;
  input.position = position;
  input.total = session.totalFrames;
  input.done = done;
  // Setup receives the timeline. Subsequent calls partition the actual PCM
  // consumed by the device, even if the GUI misses a timer deadline.
  const int end = input.callback_index == 0 ? input.total : position;
  const auto* pcm = reinterpret_cast<const qint16*>(session.pcmData.constData());
  input.interleaved.reserve((end - cb->position) * input.num_channels);
  for (int i = cb->position * input.num_channels; i < end * input.num_channels; ++i) {
    input.interleaved.push_back(pcm[i] / 32768.0);
  }
  cb->position = position;
  std::map<uint64_t, AuxObj> graphics;
  std::string message;
  const bool ok = engine_.invokePlaybackCallback(id, cb->spec, input, graphics, message);
  if (!ok || !message.empty()) {
    const QString prefix = ok ? QString() : QStringLiteral("Playback callback error in ");
    commandBox_->appendAsyncOutput(prefix + QString::fromStdString(cb->spec.name + ": " + message));
  }
  if (!ok) return false;

  QSet<SignalGraphWindow*> changed;
  for (const auto& [handle, obj] : graphics) {
    auto* owner = graphWindowForHandle(handle);
    if (!owner) continue;
    auto member = [object = obj](const char* key) {
      return numericVectorFromAuxObj(aux_get_struct_member(object, key));
    };
    auto limits = [&](const char* key) {
      auto v = member(key);
      if (v && (v->size() != 2 || !std::isfinite(v->back() - v->front()) || v->back() <= v->front())) {
        v.reset();
      }
      return v;
    };
    auto& model = owner->graphicsModelMutable();
    if (auto* axes = model.axesByIdMutable(handle)) {
      if (auto v = member("pos"); v && v->size() == 4 && (*v)[2] > 0 && (*v)[3] > 0 &&
          std::all_of(v->begin(), v->end(), [](double x) { return x >= 0 && x <= 1; })) {
        axes->common.pos = {(*v)[0], (*v)[1], (*v)[2], (*v)[3]};
      }
      if (auto v = limits("xlim")) owner->setAxesXLim(handle, {v->front(), v->back()});
      if (auto v = limits("ylim")) owner->setAxesYLim(handle, {v->front(), v->back()});
      if (auto v = member("selrange"); v && v->size() == 2) {
        owner->setSelectedRange(handle, v->front(), v->back());
      } else if (auto range = aux_get_struct_member(obj, "selrange"); range && !aux_vector_length(range)) {
        owner->clearSelectedRange(handle);
      }
    } else if (auto* line = model.lineByIdMutable(handle)) {
      auto x = member("xdata");
      auto y = member("ydata");
      if ((x ? x->size() : line->xdata.size()) != (y ? y->size() : line->ydata.size())) {
        commandBox_->appendAsyncOutput("Playback callback line coordinates have different lengths.");
        return false;
      }
      if (x) line->xdata = std::move(*x);
      if (y) line->ydata = std::move(*y);
      if (auto v = member("drawallsamples"); v && v->size() == 1) line->drawAllSamples = v->front() != 0;
      if (auto v = member("color"); v && v->size() == 3 &&
          std::all_of(v->begin(), v->end(), [](double x) { return x >= 0 && x <= 1; })) {
        line->common.color = QColor::fromRgbF((*v)[0], (*v)[1], (*v)[2]);
      }
    }
    changed.insert(owner);
  }
  for (auto* owner : changed) owner->refreshGraphics();
  return true;
}

void MainWindow::playbackTick(std::uint64_t id) {
  auto it = playbackSessions_.find(id);
  if (it == playbackSessions_.end() || it->second.paused) return;
  auto& session = it->second;
  auto cb = session.callback;
  const int position = session.sink
      ? std::clamp<int>(session.sink->processedUSecs() * session.sampleRate / 1000000, cb->position, session.totalFrames)
      : 0;
  if (!cb->timer->isActive()) cb->timer->start();
  if (!cb->index || (position > cb->position && position < session.totalFrames)) {
    const bool ok = deliverPlaybackCallback(session, position, false);
    // The UDF can itself stop playback.
    it = playbackSessions_.find(id);
    if (it == playbackSessions_.end()) return;
    if (!ok) {
      std::string error;
      controlPlaybackHandle(id, auxPlaybackCommand::AUX_PLAYBACK_STOP, error);
      return;
    }
    if (it->second.paused) return;
    if (!it->second.sink) openPlaybackSink(it->second);
    engine_.updateRuntimeHandleMembers(id, {{"prog", 100.0 * position / it->second.totalFrames}});
    emit runtimeHandleMembersChanged();
  }
}

void MainWindow::openPlaybackSink(PlaybackSession& session) {
  QAudioFormat fmt;
  fmt.setSampleRate(session.sampleRate);
  fmt.setChannelCount(session.channelCount);
  fmt.setSampleFormat(QAudioFormat::Int16);

  session.sink = new QAudioSink(session.output, fmt, this);
  connect(session.sink, &QAudioSink::stateChanged, this, [this](QAudio::State) {
    refreshPlaybackHandles();
  }, Qt::QueuedConnection);
  session.sink->start(session.buffer);
}

bool MainWindow::controlPlaybackHandle(std::uint64_t handleId,
                                       auxPlaybackCommand command,
                                       std::string& err) {
  const auto stream = streamPlayers_.find(handleId);
  if (stream != streamPlayers_.end()) {
    auto* player = stream->second;
    switch (command) {
      case auxPlaybackCommand::AUX_PLAYBACK_PAUSE:
        player->pause();
        break;
      case auxPlaybackCommand::AUX_PLAYBACK_RESUME:
        player->play();
        break;
      case auxPlaybackCommand::AUX_PLAYBACK_STOP:
        player->stop();
        streamPlayers_.erase(stream);
        player->deleteLater();
        engine_.updateRuntimeHandleMembers(handleId, {{"active", 0}, {"paused", 0}, {"prog", 100}, {"durLeft", 0}});
        return true;
    }
    engine_.updateRuntimeHandleMembers(handleId, {{"paused", command == auxPlaybackCommand::AUX_PLAYBACK_PAUSE ? 1.0 : 0.0}});
    return true;
  }
  auto it = playbackSessions_.find(handleId);
  if (it == playbackSessions_.end()) {
    err = "Invalid or inactive playback handle.";
    return false;
  }

  if (it->second.callback) {
    auto& session = it->second;
    if (command == auxPlaybackCommand::AUX_PLAYBACK_STOP) {
      if (session.sink) {
        session.sink->disconnect(this);
        session.sink->stop();
        session.sink->deleteLater();
      }
      session.buffer->deleteLater();
      playbackSessions_.erase(it);
      engine_.updateRuntimeHandleMembers(handleId, {{"active", 0}, {"paused", 0}});
    } else {
      const bool pause = command == auxPlaybackCommand::AUX_PLAYBACK_PAUSE;
      if (session.paused == pause) return true;
      session.paused = pause;
      if (session.sink) {
        if (pause) session.sink->suspend();
        else session.sink->resume();
      }
      if (pause) session.callback->timer->stop();
      else QTimer::singleShot(0, this, [this, handleId] { playbackTick(handleId); });
      engine_.updateRuntimeHandleMembers(handleId, {{"paused", pause ? 1.0 : 0.0}});
    }
    emit runtimeHandleMembersChanged();
    return true;
  }

  if (command != auxPlaybackCommand::AUX_PLAYBACK_STOP) {
    PlaybackSession& session = it->second;
    if (dynamic_cast<ProgressivePlaybackDevice*>(session.buffer)) {
      if (command == auxPlaybackCommand::AUX_PLAYBACK_PAUSE) {
        session.paused = true;
        if (session.sink) session.sink->suspend();
        engine_.updateRuntimeHandleMembers(handleId, {{"paused", 1.0}});
        return true;
      }
      if (command == auxPlaybackCommand::AUX_PLAYBACK_RESUME) {
        session.paused = false;
        if (session.sink) session.sink->resume();
        else openPlaybackSink(session);
        engine_.updateRuntimeHandleMembers(handleId, {{"paused", 0.0}});
        return true;
      }
    }
    switch (command) {
      case auxPlaybackCommand::AUX_PLAYBACK_PAUSE: {
        if (session.paused) {
          return true;
        }
        if (varAudioSink_) {
          varAudioSink_->disconnect(this);
          varAudioSink_->reset();
          varAudioSink_->stop();
          delete varAudioSink_;
          varAudioSink_ = nullptr;
        }
        if (varAudioBuffer_) {
          varAudioBuffer_->close();
          delete varAudioBuffer_;
          varAudioBuffer_ = nullptr;
        }
        varPcmData_.clear();

        for (auto& entry : playbackSessions_) {
          PlaybackSession& other = entry.second;
          if (other.sink && other.buffer) {
            const qint64 bytesConsumed =
                other.pcmData.size() - std::max<qint64>(0, other.buffer->bytesAvailable());
            other.pausedBytes = std::clamp<qint64>(bytesConsumed, 0, other.pcmData.size());
          }
          if (other.buffer) {
            other.buffer->close();
          }
          if (other.sink) {
            other.sink->disconnect(this);
            other.sink->reset();
            other.sink->stop();
            delete other.sink;
            other.sink = nullptr;
          }
          if (other.buffer) {
            delete other.buffer;
            other.buffer = nullptr;
          }
          other.paused = true;
        }
        refreshVariables();
        return true;
      }
      case auxPlaybackCommand::AUX_PLAYBACK_RESUME: {
        if (!session.paused) {
          return true;
        }
        if (session.pausedBytes >= session.pcmData.size()) {
          err = "Invalid or inactive playback handle.";
          return false;
        }
        session.buffer = new QBuffer(this);
        static_cast<QBuffer*>(session.buffer)->setData(session.pcmData);
        session.buffer->open(QIODevice::ReadOnly);
        session.buffer->seek(session.pausedBytes);
        openPlaybackSink(session);
        session.paused = false;
        refreshVariables();
        return true;
      }
      default:
        err = "Playback command not available yet.";
        return false;
    }
  }

  if (varAudioSink_) {
    varAudioSink_->disconnect(this);
    varAudioSink_->reset();
    varAudioSink_->stop();
    delete varAudioSink_;
    varAudioSink_ = nullptr;
  }
  if (varAudioBuffer_) {
    varAudioBuffer_->close();
    delete varAudioBuffer_;
    varAudioBuffer_ = nullptr;
  }
  varPcmData_.clear();

  for (auto& entry : playbackSessions_) {
    PlaybackSession& session = entry.second;
    updatePlaybackStats(session);
    engine_.updateRuntimeHandleMembers(session.handleId, {{"repeat_left", 0.0}, {"prog", 100.0}, {"active", 0.0}, {"paused", 0.0}});
    if (session.buffer) {
      session.buffer->close();
    }
    if (session.sink) {
      session.sink->disconnect(this);
      session.sink->reset();
      session.sink->stop();
      delete session.sink;
      session.sink = nullptr;
    }
    if (session.buffer) {
      delete session.buffer;
      session.buffer = nullptr;
    }
    session.pcmData.clear();
  }
  playbackSessions_.clear();
  refreshVariables();
  return true;
}

bool MainWindow::recordAudio(int deviceId,
                             int sampleRate,
                             int channelCount,
                             double durationMs,
                             auxRecordResult& result,
                             std::string& err) {
  result = auxRecordResult{};
  if (sampleRate <= 0) {
    err = "record() requires a positive sample rate.";
    return false;
  }
  if (channelCount != 1 && channelCount != 2) {
    err = "record() supports only mono or stereo capture.";
    return false;
  }
  if (!(durationMs > 0.0)) {
    err = "record() requires a positive duration.";
    return false;
  }

  const QAudioDevice selected = recordingInput(deviceId, err);
  if (selected.isNull()) {
    return false;
  }

  QAudioFormat fmt = selected.preferredFormat();
  if (fmt.sampleRate() <= 0 || fmt.channelCount() <= 0 || fmt.sampleFormat() == QAudioFormat::Unknown) {
    err = "The selected audio input device does not expose a usable recording format.";
    return false;
  }

  const int bytesPerSample = fmt.bytesPerSample();
  const int captureChannels = fmt.channelCount();
  if (bytesPerSample <= 0 || captureChannels <= 0) {
    err = "The selected audio input format is invalid.";
    return false;
  }
  if (channelCount == 2 && captureChannels < 2) {
    err = QString("Requested stereo capture, but selected input device '%1' provides only %2 channel(s).")
              .arg(selected.description())
              .arg(captureChannels)
              .toStdString();
    return false;
  }

  QMicrophonePermission microphonePermission;
  Qt::PermissionStatus permissionStatus = qApp->checkPermission(microphonePermission);
  if (permissionStatus == Qt::PermissionStatus::Undetermined) {
    QEventLoop permissionLoop;
    qApp->requestPermission(microphonePermission, this, [&](const QPermission& permission) {
      permissionStatus = qApp->checkPermission(permission);
      permissionLoop.quit();
    });
    permissionLoop.exec();
  }
  if (permissionStatus != Qt::PermissionStatus::Granted) {
    err = "Microphone permission was denied for auxlab2.";
    return false;
  }

  const int bytesPerFrame = fmt.bytesPerFrame();
  const double inputFrames = durationMs * fmt.sampleRate() / 1000.0;
  const double outputFrames = durationMs * sampleRate / 1000.0;
  if (!std::isfinite(inputFrames) || inputFrames >= std::numeric_limits<qsizetype>::max() / bytesPerFrame ||
      outputFrames > std::numeric_limits<unsigned int>::max()) {
    err = "Requested recording is too long.";
    return false;
  }
  const qsizetype captureFrames = std::max<qsizetype>(1, std::llround(inputFrames));
  const qsizetype targetFrames = std::max<qsizetype>(1, std::llround(outputFrames));
  AudioCaptureSink sink;
  sink.openForCapture(selected, fmt);
  QAudioSource source(selected, fmt);
  // Allow for short stalls in GUI event delivery without losing microphone input.
  source.setBufferSize(std::max<qsizetype>(source.bufferSize(), fmt.bytesForDuration(500000)));
  std::string runtimeErr;
  QEventLoop loop;
  QElapsedTimer lastProgress;
  QTimer monitor;
  qsizetype received = 0;
  qint64 nextUpdateMs = 0;
  QObject::connect(&monitor, &QTimer::timeout, &loop, [&]() {
    const qsizetype frames = sink.capturedBytes() / bytesPerFrame;
    if (frames >= captureFrames) {
      loop.quit();
      return;
    }
    if (frames == received) {
      if (lastProgress.elapsed() >= 5000) {
        runtimeErr = received ? "Microphone stopped delivering audio." : "No audio received from microphone.";
        loop.quit();
      }
      return;
    }
    received = frames;
    lastProgress.restart();
    const qint64 recordedMs = fmt.durationForFrames(frames) / 1000;
    if (recordedMs >= nextUpdateMs) {
      statusBar()->showMessage(QString("Recording… %1 / %2 ms").arg(recordedMs).arg(durationMs));
      nextUpdateMs = recordedMs + 100;
    }
  });
  QObject::connect(&source, &QAudioSource::stateChanged, &loop, [&](QAudio::State state) {
    if (state == QAudio::StoppedState && source.error() != QAudio::NoError) {
      switch (source.error()) {
        case QAudio::OpenError:
          runtimeErr = "Failed to open the audio input device.";
          break;
        case QAudio::IOError:
          runtimeErr = "Audio input I/O error.";
          break;
        case QAudio::UnderrunError:
          runtimeErr = "Audio input underrun.";
          break;
        case QAudio::FatalError:
          runtimeErr = "Fatal audio input error.";
          break;
        default:
          runtimeErr = "Audio capture stopped unexpectedly.";
          break;
      }
      loop.quit();
    }
  });
  statusBar()->showMessage("Starting microphone…");
  source.start(&sink);
  if (source.state() == QAudio::StoppedState) {
    statusBar()->clearMessage();
    err = runtimeErr.empty() ? "Failed to start audio capture." : runtimeErr;
    return false;
  }

  // Count actual input frames. Device startup and buffering are outside the requested duration.
  lastProgress.start();
  monitor.start(10);
  loop.exec();
  monitor.stop();
  source.stop();
  statusBar()->clearMessage();
  if (!runtimeErr.empty()) {
    err = runtimeErr;
    return false;
  }

  const QByteArray rawData = sink.snapshot();
  if (rawData.size() / bytesPerFrame < captureFrames) {
    err = "Audio capture ended before the requested duration.";
    return false;
  }
  statusBar()->showMessage(QString("Recorded %1 ms").arg(durationMs), 2000);
  result.sample_rate = sampleRate;
  result.num_channels = channelCount;
  result.interleaved.reserve(static_cast<size_t>(targetFrames) * static_cast<size_t>(channelCount));

  std::vector<double> capturedInterleaved;
  capturedInterleaved.reserve(static_cast<size_t>(captureFrames) * static_cast<size_t>(captureChannels));

  const char* base = rawData.constData();
  for (qsizetype frame = 0; frame < captureFrames; ++frame) {
    const char* framePtr = base + frame * bytesPerFrame;
    for (int ch = 0; ch < captureChannels; ++ch) {
      const char* samplePtr = framePtr + ch * bytesPerSample;
      capturedInterleaved.push_back(decodeAudioSample(fmt.sampleFormat(), samplePtr));
    }
  }

  auto sourceSampleAt = [&](qsizetype frameIndex, int requestedChannel) -> double {
    frameIndex = std::clamp<qsizetype>(frameIndex, 0, captureFrames - 1);
    if (captureChannels == 1) {
      return capturedInterleaved[static_cast<size_t>(frameIndex)];
    }
    if (channelCount == 1) {
      const size_t baseIndex = static_cast<size_t>(frameIndex) * static_cast<size_t>(captureChannels);
      double sum = 0.0;
      for (int ch = 0; ch < captureChannels; ++ch) {
        sum += capturedInterleaved[baseIndex + static_cast<size_t>(ch)];
      }
      return sum / static_cast<double>(captureChannels);
    }
    const int srcCh = std::min(requestedChannel, captureChannels - 1);
    return capturedInterleaved[static_cast<size_t>(frameIndex) * static_cast<size_t>(captureChannels) +
                               static_cast<size_t>(srcCh)];
  };

  const double ratio = static_cast<double>(fmt.sampleRate()) / static_cast<double>(sampleRate);
  for (qsizetype outFrame = 0; outFrame < targetFrames; ++outFrame) {
    const double srcPos = static_cast<double>(outFrame) * ratio;
    const qsizetype srcIndex0 = static_cast<qsizetype>(std::floor(srcPos));
    const qsizetype srcIndex1 = std::min(captureFrames - 1, srcIndex0 + 1);
    const double frac = srcPos - static_cast<double>(srcIndex0);
    for (int outCh = 0; outCh < channelCount; ++outCh) {
      const double s0 = sourceSampleAt(srcIndex0, outCh);
      const double s1 = sourceSampleAt(srcIndex1, outCh);
      result.interleaved.push_back(std::clamp(s0 + (s1 - s0) * frac, -1.0, 1.0));
    }
  }

  return !result.interleaved.empty();
}

bool MainWindow::startAsyncRecordHandle(std::uint64_t handleId,
                                        const auxAsyncRecordSpec& spec,
                                        std::string& err) {
  if (handleId == 0) {
    err = "Invalid recording handle id.";
    return false;
  }
  if (recordingSessions_.find(handleId) != recordingSessions_.end()) {
    err = "Recording handle is already active.";
    return false;
  }
  if (spec.sample_rate <= 0) {
    err = "Async record requires a positive sample rate.";
    return false;
  }
  if (spec.num_channels != 1 && spec.num_channels != 2) {
    err = "Async record supports only mono or stereo capture.";
    return false;
  }
  if (!(spec.block_ms > 0.0)) {
    err = "Async record requires a positive block duration.";
    return false;
  }
  if (!(spec.duration_ms > 0.0 || spec.duration_ms == -1.0)) {
    err = "Async record duration must be positive or -1.";
    return false;
  }
  if (spec.callback_name.empty()) {
    err = "Async record callback name is empty.";
    return false;
  }

  {
    std::string reloadErr;
    bool reloaded = false;
    if (!currentUdfFilePath_.isEmpty()) {
      const QFileInfo currentInfo(currentUdfFilePath_);
      if (currentInfo.exists() &&
          currentInfo.completeBaseName().compare(QString::fromStdString(spec.callback_name), Qt::CaseInsensitive) == 0) {
        reloaded = engine_.loadUdfFile(currentUdfFilePath_.toStdString(), reloadErr);
      }
    }
    if (!reloaded) {
      reloaded = engine_.reloadUdfByName(spec.callback_name, reloadErr);
    }
    if (!reloaded) {
      err = reloadErr.empty() ? ("Failed to reload callback UDF '" + spec.callback_name + "'.") : reloadErr;
      return false;
    }
  }

  const QAudioDevice selected = recordingInput(spec.device_id, err);
  if (selected.isNull()) {
    return false;
  }

  QAudioFormat fmt = selected.preferredFormat();
  if (fmt.sampleRate() <= 0 || fmt.channelCount() <= 0 || fmt.sampleFormat() == QAudioFormat::Unknown) {
    err = "The selected audio input device does not expose a usable recording format.";
    return false;
  }
  if (spec.num_channels == 2 && fmt.channelCount() < 2) {
    err = QString("Requested stereo capture, but selected input device '%1' provides only %2 channel(s).")
              .arg(selected.description())
              .arg(fmt.channelCount())
              .toStdString();
    return false;
  }

  QMicrophonePermission microphonePermission;
  Qt::PermissionStatus permissionStatus = qApp->checkPermission(microphonePermission);
  if (permissionStatus == Qt::PermissionStatus::Undetermined) {
    QEventLoop permissionLoop;
    qApp->requestPermission(microphonePermission, this, [&](const QPermission& permission) {
      permissionStatus = qApp->checkPermission(permission);
      permissionLoop.quit();
    });
    permissionLoop.exec();
  }
  if (permissionStatus != Qt::PermissionStatus::Granted) {
    err = "Microphone permission was denied for auxlab2.";
    return false;
  }

  auto session = RecordingSession{};
  session.handleId = handleId;
  session.sampleRate = spec.sample_rate;
  session.channelCount = spec.num_channels;
  session.deviceId = spec.device_id;
  session.callbackName = QString::fromStdString(spec.callback_name);
  session.callbackIndex = 0;
  session.callbackOpenDelivered = false;
  session.captureSampleRate = fmt.sampleRate();
  session.captureChannels = fmt.channelCount();
  session.captureBytesPerSample = fmt.bytesPerSample();
  session.captureSampleFormat = static_cast<int>(fmt.sampleFormat());
  session.durationMs = spec.duration_ms;
  session.blockMs = spec.block_ms;
  if (spec.duration_ms > 0.0) {
    const double inputFrames = spec.duration_ms * fmt.sampleRate() / 1000.0;
    const double outputFrames = spec.duration_ms * spec.sample_rate / 1000.0;
    if (inputFrames >= std::numeric_limits<qsizetype>::max() / fmt.bytesPerFrame() ||
        outputFrames > std::numeric_limits<unsigned int>::max()) {
      err = "Requested recording is too long.";
      return false;
    }
    session.inputLimit = std::max<qsizetype>(1, std::llround(inputFrames));
    session.outputLimit = std::max<qsizetype>(1, std::llround(outputFrames));
  }
  session.active = true;
  session.paused = false;
  session.source = new QAudioSource(selected, fmt, this);
  auto* sink = new AudioCaptureSink(this);
  sink->openForCapture(selected, fmt);
  session.sink = sink;

  session.source->setBufferSize(std::max<qsizetype>(session.source->bufferSize(), fmt.bytesForDuration(500000)));
  statusBar()->showMessage("Starting microphone…");
  session.source->start(session.sink);
  if (session.source->state() == QAudio::StoppedState) {
    statusBar()->clearMessage();
    err = "Failed to start async audio capture.";
    session.sink->deleteLater();
    session.source->deleteLater();
    return false;
  }

  // Monitor input independently of the user-configurable callback poll interval.
  session.captureMonitor = new QTimer(this);
  connect(session.captureMonitor, &QTimer::timeout, this, [this, handleId]() {
    monitorRecording(handleId);
  });
  session.lastProgress.start();
  session.captureMonitor->start(10);
  recordingSessions_[handleId] = session;
  lastStartedAsyncRecordHandle_ = handleId;
  lastStartedAsyncRecordCallback_ = session.callbackName;
  engine_.updateRuntimeHandleMembers(handleId,
                                     {{"fs", static_cast<double>(spec.sample_rate)},
                                      {"channels", static_cast<double>(spec.num_channels)},
                                      {"dur", spec.duration_ms},
                                      {"block", spec.block_ms},
                                      {"durRec", 0.0},
                                      {"durLeft", spec.duration_ms > 0.0 ? spec.duration_ms : 0.0},
                                      {"prog", 0.0},
                                      {"active", 1.0},
                                      {"paused", 0.0}});
  refreshVariables();
  return true;
}

void MainWindow::monitorRecording(std::uint64_t handleId) {
  auto it = recordingSessions_.find(handleId);
  if (it == recordingSessions_.end()) return;
  RecordingSession& session = it->second;
  if (session.paused || !session.source) return;

  const qsizetype frames = session.sink->capturedBytes() / session.captureBytesPerSample / session.captureChannels;
  if (session.inputLimit > 0 && frames >= session.inputLimit) {
    std::string ignored;
    controlAsyncRecordHandle(handleId, auxRecordCommand::AUX_RECORD_STOP, ignored);
    return;
  }
  if (frames == session.observedFrames) {
    if (session.source->state() == QAudio::StoppedState || session.lastProgress.elapsed() >= 5000) {
      finishRecordingSession(handleId, false);
      appendConsoleMessage("Recording stopped because the microphone stopped delivering audio.");
      refreshVariables();
    }
    return;
  }
  session.lastProgress.restart();
  const auto elapsedMs = [&](qsizetype count) {
    return static_cast<qint64>(1000.0 * count / session.captureSampleRate);
  };
  const auto ms = elapsedMs(frames);
  if (session.waitingForInput || ms / 100 != elapsedMs(session.observedFrames) / 100) {
    session.waitingForInput = false;
    statusBar()->showMessage(session.inputLimit
        ? QString("Recording… %1 / %2 ms").arg(ms).arg(session.durationMs)
        : QString("Recording… %1 ms").arg(ms));
  }
  session.observedFrames = frames;
}

void MainWindow::RecordingSession::stopCapture() {
  if (captureMonitor) {
    captureMonitor->stop();
    captureMonitor->deleteLater();
    captureMonitor = nullptr;
  }
  if (source) {
    source->stop();
    source->deleteLater();
    source = nullptr;
  }
}

void MainWindow::finishRecordingSession(std::uint64_t handleId, bool completed) {
  auto it = recordingSessions_.find(handleId);
  if (it == recordingSessions_.end()) {
    return;
  }
  RecordingSession& session = it->second;
  session.stopCapture();
  if (session.sink) {
    session.sink->close();
    session.sink->deleteLater();
  }
  const double durRecMs =
      1000.0 * static_cast<double>(session.outputFramesProduced) / static_cast<double>(std::max(1, session.sampleRate));
  std::map<std::string, double> members{{"active", 0.0}, {"paused", 0.0}};
  if (session.durationMs > 0.0) {
    if (completed) {
      members["durRec"] = session.durationMs;
      members["durLeft"] = 0.0;
      members["prog"] = 100.0;
    } else {
      members["durRec"] = durRecMs;
      members["durLeft"] = std::max(0.0, session.durationMs - durRecMs);
      members["prog"] = std::clamp(100.0 * durRecMs / session.durationMs, 0.0, 100.0);
    }
  } else {
    members["durRec"] = durRecMs;
    members["durLeft"] = 0.0;
    members["prog"] = 0.0;
  }
  engine_.updateRuntimeHandleMembers(handleId, members);
  recordingSessions_.erase(it);
  if (recordingSessions_.empty()) {
    if (completed) {
      statusBar()->showMessage(QString("Recorded %1 ms").arg(members["durRec"]), 2000);
    } else {
      statusBar()->clearMessage();
    }
  }
}

bool MainWindow::controlAsyncRecordHandle(std::uint64_t handleId,
                                          auxRecordCommand command,
                                          std::string& err) {
  auto it = recordingSessions_.find(handleId);
  if (it == recordingSessions_.end()) {
    err = "Invalid or inactive recording handle.";
    return false;
  }

  RecordingSession& session = it->second;
  switch (command) {
    case auxRecordCommand::AUX_RECORD_STOP: {
      // Freeze the sink before draining the last complete blocks.
      session.stopCapture();
      processRecordingSessions(&session);
      if (recordingSessions_.find(handleId) == recordingSessions_.end()) {
        return true;  // Callback failure already closed the session.
      }

      if (!session.pendingConvertedInterleaved.empty()) {
        session.readyBlocks.push_back(session.pendingConvertedInterleaved);
        session.pendingConvertedInterleaved.clear();
      }

      const bool previousSuppressWindowActivation = suppressWindowActivation_;
      suppressWindowActivation_ = true;
      while (!session.readyBlocks.empty()) {
        auxRecordCallbackPayload payload;
        payload.sample_rate = session.sampleRate;
        payload.num_channels = session.channelCount;
        payload.callback_index = session.callbackIndex + 1;
        payload.interleaved = std::move(session.readyBlocks.front());
        session.readyBlocks.erase(session.readyBlocks.begin());

        std::string output;
        if (!engine_.invokeRecordCallback(session.handleId, session.callbackName.toStdString(), payload, output)) {
          err = output.empty() ? "Error in recording callback during final flush." : output;
          appendConsoleMessage(QString("Error in recording callback %1: %2")
                                   .arg(session.callbackName, QString::fromStdString(err).trimmed()));
          break;
        }
        engine_.attachRecordCallbackOutputsToHandle(session.handleId, session.handleId);
        syncRecordCallbackGraphicsOutputs(session.handleId);
        session.callbackIndex = payload.callback_index;
        if (!output.empty()) {
          appendConsoleMessage(QString::fromStdString(output).trimmed());
        }
      }
      suppressWindowActivation_ = previousSuppressWindowActivation;

      const bool completed = session.outputLimit > 0 && session.outputFramesProduced == session.outputLimit;
      finishRecordingSession(handleId, completed);
      refreshVariables();
      return true;
    }
    case auxRecordCommand::AUX_RECORD_PAUSE: {
      if (!session.source) {
        err = "Recording session is not running.";
        return false;
      }
      processRecordingSessions(&session);
      if (recordingSessions_.find(handleId) == recordingSessions_.end()) {
        err = "Recording stopped after a callback error.";
        return false;
      }
      // A pause can arrive between the last input block and the monitor tick.
      if (session.inputLimit && session.rawBytesConsumed / session.captureBytesPerSample /
                                    session.captureChannels >= session.inputLimit) {
        return controlAsyncRecordHandle(handleId, auxRecordCommand::AUX_RECORD_STOP, err);
      }
      session.source->suspend();
      session.captureMonitor->stop();
      statusBar()->showMessage("Recording paused");
      session.paused = true;
      engine_.updateRuntimeHandleMembers(handleId, {{"paused", 1.0}});
      refreshVariables();
      return true;
    }
    case auxRecordCommand::AUX_RECORD_RESUME: {
      if (!session.source) {
        err = "Recording session is not running.";
        return false;
      }
      if (!session.paused) {
        return true;
      }
      // Buffered pre-pause audio must not trigger the recording indicator.
      session.observedFrames = session.sink->prepareForResume() / session.captureBytesPerSample / session.captureChannels;
      session.waitingForInput = true;
      session.source->resume();
      session.lastProgress.restart();
      session.captureMonitor->start();
      statusBar()->showMessage("Resuming microphone…");
      session.paused = false;
      engine_.updateRuntimeHandleMembers(handleId, {{"paused", 0.0}});
      refreshVariables();
      return true;
    }
  }

  err = "Unsupported async record command.";
  return false;
}

void MainWindow::updatePlaybackStats(PlaybackSession& session) {
  const auto now = std::chrono::steady_clock::now();
  // Some sinks report UnderrunError when they reach normal EOF.
  const bool starved = session.sink && !session.paused && session.buffer && !session.buffer->atEnd()
      && session.sink->error() == QAudio::UnderrunError;
  if (starved && !session.deviceStarved) {
    ++session.deviceUnderflows;
    session.deviceStarvedSince = now;
  }
  if (!starved && session.deviceStarved)
    session.deviceStarvedMs += std::chrono::duration<double, std::milli>(now-session.deviceStarvedSince).count();
  session.deviceStarved = starved;
  double ms = session.deviceStarvedMs;
  if (starved) ms += std::chrono::duration<double, std::milli>(now-session.deviceStarvedSince).count();
  double count = session.deviceUnderflows;
  std::map<std::string, double> stats;
  if (auto* reader = dynamic_cast<ProgressivePlaybackDevice*>(session.buffer)) {
    stats["source_underflow_count"] = reader->episodes.load();
    count += stats["source_underflow_count"];
    ms += 1000.0 * reader->silence.load() / session.sampleRate;
    stats["underflow_blocks"] = reader->shortRequests.load();
    stats["blocks_requested"] = reader->requests.load();
  }
  stats["underflow_count"] = count;
  stats["underflow_duration"] = ms;
  engine_.updateRuntimeHandleMembers(session.handleId, stats);
}

void MainWindow::refreshPlaybackHandles() {
  if (playbackSessions_.empty()) return;
  bool anyFinished = false;
  std::vector<PlaybackSession> completed;
  for (auto it = playbackSessions_.begin(); it != playbackSessions_.end();) {
    PlaybackSession& session = it->second;
    if (!session.sink) {
      if (session.callback || session.paused || dynamic_cast<ProgressivePlaybackDevice*>(session.buffer)) {
        ++it;
        continue;
      }
      anyFinished = true;
      it = playbackSessions_.erase(it);
      continue;
    }

    const qsizetype bytesPerFrame = session.channelCount * static_cast<int>(sizeof(qint16));
    const qint64 bytesConsumed = session.buffer
        ? (session.pcmData.size() - std::max<qint64>(0, session.buffer->bytesAvailable()))
        : 0;
    int framesConsumed = bytesPerFrame > 0
        ? static_cast<int>(std::clamp<qint64>(bytesConsumed / bytesPerFrame, 0, session.totalFrames))
        : 0;
    if (auto* reader = dynamic_cast<ProgressivePlaybackDevice*>(session.buffer))
      framesConsumed = reader->consumed.load();
    updatePlaybackStats(session);
    int completedSegments = 0;
    while (completedSegments < static_cast<int>(session.segmentEndFrames.size()) &&
           framesConsumed >= session.segmentEndFrames[static_cast<size_t>(completedSegments)]) {
      ++completedSegments;
    }
    const int repeatLeft = std::max(0, static_cast<int>(session.segmentEndFrames.size()) - completedSegments - 1);
    if (session.callback) framesConsumed = session.callback->position;
    const double prog = session.totalFrames > 0
        ? 100.0 * static_cast<double>(framesConsumed) / static_cast<double>(session.totalFrames)
        : 100.0;

    engine_.updateRuntimeHandleMembers(session.handleId,
                                       {{"repeat_left", static_cast<double>(repeatLeft)},
                                        {"prog", std::clamp(prog, 0.0, 100.0)}});

    if (session.sink->state() == QAudio::IdleState) {
      if (auto* reader = dynamic_cast<ProgressivePlaybackDevice*>(session.buffer); reader && !reader->atEnd()) {
        // An idle device can request more audio when a sequential source
        // signals readiness. Source starvation itself is handled in readData.
        emit reader->readyRead();
        ++it;
        continue;
      }
    }
    if (session.sink->state() == QAudio::IdleState || session.sink->state() == QAudio::StoppedState) {
      QAudioSink* finishedSink = session.sink;
      QIODevice* finishedBuffer = session.buffer;
      const bool failed = finishedSink->state() == QAudio::StoppedState && finishedSink->error() != QAudio::NoError;
      if (failed) {
        commandBox_->appendAsyncOutput(QStringLiteral("Playback stopped with audio output error %1.")
                                           .arg(static_cast<int>(finishedSink->error())));
      }
      engine_.updateRuntimeHandleMembers(session.handleId, {{"repeat_left", 0.0}, {"prog", failed ? prog : 100.0},
                                                            {"active", 0.0}, {"paused", 0.0}});
      session.sink = nullptr;
      session.buffer = nullptr;
      anyFinished = true;
      if (session.callback && !failed) completed.push_back(std::move(session));
      it = playbackSessions_.erase(it);
      if (finishedSink) {
        finishedSink->stop();
        finishedSink->deleteLater();
      }
      if (finishedBuffer) {
        finishedBuffer->close();
        finishedBuffer->deleteLater();
      }
      continue;
    }
    ++it;
  }
  for (const auto& session : completed) {
    deliverPlaybackCallback(session, session.totalFrames, true);
  }
  if (anyFinished) {
    refreshVariables();
  }
  emit runtimeHandleMembersChanged();
}

void MainWindow::openStructMembersForPath(const QString& path) {
  if (path.isEmpty()) {
    return;
  }

  const auto members = engine_.listStructMembers(path.toStdString());
  if (members.empty()) {
    const auto handleId = graphicsHandleIdForVariable(path);
    if (!handleId.has_value()) {
      return;
    }

    auto* w = new TextObjectWindow(path, graphicsHandleDump(*handleId));
    w->setAttribute(Qt::WA_DeleteOnClose, true);
    trackWindow(path, w, WindowKind::Text);
    w->show();
    return;
  }

  auto* w = new StructMembersWindow(path, members);
  w->setAttribute(Qt::WA_DeleteOnClose, true);
  connect(w, &StructMembersWindow::requestOpenGraph, this, &MainWindow::openSignalGraphForPath);
  connect(w, &StructMembersWindow::requestPlayAudio, this, &MainWindow::playAudioForPath);
  connect(w, &StructMembersWindow::requestOpenDetail, this, &MainWindow::openPathDetailDeferred);
  const auto type = engine_.getValueType(path.toStdString());
  if (type && (*type & kDisplayTypebitHandle)) {
    connect(this, &MainWindow::runtimeHandleMembersChanged, w,
            [owner = QPointer<MainWindow>(this), w, scope = engine_.activeContext()] {
              if (owner && scope == owner->engine_.activeContext()) {
                w->setMembers(owner->engine_.listStructMembers(w->structPath().toStdString()));
              }
            }, Qt::QueuedConnection);
  }
  trackWindow(path, w, WindowKind::Text);
  w->show();
}

void MainWindow::openCellMembersForPath(const QString& path) {
  if (path.isEmpty()) {
    return;
  }

  const auto members = engine_.listCellMembers(path.toStdString());
  if (members.empty()) {
    return;
  }

  auto* w = new CellMembersWindow(path, members);
  w->setAttribute(Qt::WA_DeleteOnClose, true);
  connect(w, &CellMembersWindow::requestOpenGraph, this, &MainWindow::openSignalGraphForPath);
  connect(w, &CellMembersWindow::requestPlayAudio, this, &MainWindow::playAudioForPath);
  connect(w, &CellMembersWindow::requestOpenDetail, this, &MainWindow::openPathDetailDeferred);
  trackWindow(path, w, WindowKind::Text);
  w->show();
}

void MainWindow::trackWindow(const QString& varName, QWidget* window, WindowKind kind, bool variableBacked) {
  ScopedWindow s;
  s.varName = varName;
  s.variableBacked = variableBacked;
  s.scope = engine_.activeContext();
  s.kind = kind;
  s.window = window;
  scopedWindows_.push_back(s);
  window->installEventFilter(this);
  auto* graphWindow = qobject_cast<SignalGraphWindow*>(window);
  if (graphWindow) {
    graphicsManager_.registerWindow(graphWindow);
    connect(graphWindow, &SignalGraphWindow::dockRequested, this, [this, graphWindow]() {
      dockGraphWindow(graphWindow);
    });
    connect(graphWindow, &QWidget::windowTitleChanged, this, [this, graphWindow]() {
      const int index = embeddedGraphTabIndex(graphWindow);
      if (index >= 0 && figureTabs_) {
        figureTabs_->setTabText(index, graphTabTitle(graphWindow));
        figureTabs_->setTabToolTip(index, graphWindow->windowTitle());
      }
    });
    dockGraphWindow(graphWindow);
  }
  connect(window, &QObject::destroyed, this, [this, window, graphWindow]() {
    if (figureTabs_) {
      for (int i = figureTabs_->count() - 1; i >= 0; --i) {
        if (figureTabs_->widget(i) == window) {
          figureTabs_->removeTab(i);
        }
      }
      updateFigureTabControls();
    }
    if (graphWindow) {
      graphicsManager_.unregisterWindow(graphWindow);
    }
    if (lastFocusedScopedWindow_ == window) {
      lastFocusedScopedWindow_.clear();
    }
    if (prevFocusedScopedWindow_ == window) {
      prevFocusedScopedWindow_.clear();
    }
    reconcileScopedWindows();
  });

  reconcileScopedWindows();
}

int MainWindow::embeddedGraphTabIndex(SignalGraphWindow* window) const {
  if (!figureTabs_ || !window) {
    return -1;
  }
  for (int i = 0; i < figureTabs_->count(); ++i) {
    if (figureTabs_->widget(i) == window) {
      return i;
    }
  }
  return -1;
}

QString MainWindow::graphTabTitle(SignalGraphWindow* window) const {
  if (!window) {
    return {};
  }
  return window->dockTitle();
}

void MainWindow::dockGraphWindow(SignalGraphWindow* window) {
  if (!figureTabs_ || !window) {
    return;
  }

  const int existingIndex = embeddedGraphTabIndex(window);
  if (existingIndex >= 0) {
    figureTabs_->setCurrentIndex(existingIndex);
    updateFigureTabControls();
    return;
  }

  if (window->isWindow() && window->isVisible()) {
    // Docking a detached figure: remember where it was for the next detach.
    window->setLastDetachedGeometry(window->geometry());
  }
  window->hide();
  window->setDockButtonVisible(false);
  window->setWindowFlags(Qt::Widget);
  const int index = figureTabs_->addTab(window, graphTabTitle(window));
  figureTabs_->setTabToolTip(index, window->windowTitle());
  figureTabs_->setCurrentIndex(index);
  window->show();
  window->setFocus(Qt::OtherFocusReason);
  updateFigureTabControls();
}

void MainWindow::detachGraphWindow(SignalGraphWindow* window) {
  if (!figureTabs_ || !window) {
    return;
  }

  const QRect tabAreaGlobal(figureTabs_->mapToGlobal(figureTabs_->rect().topLeft()), figureTabs_->size());
  QScreen* targetScreen = QGuiApplication::screenAt(tabAreaGlobal.center());
  if (!targetScreen) {
    targetScreen = screen();
  }
  const QRect available = targetScreen ? targetScreen->availableGeometry() : QRect(0, 0, 1440, 900);
  QSize detachedSize = window->size();
  if (detachedSize.width() < 640 || detachedSize.height() < 360) {
    detachedSize = QSize(900, 460);
  }
  detachedSize.setWidth(std::min(detachedSize.width(), std::max(640, available.width())));
  detachedSize.setHeight(std::min(detachedSize.height(), std::max(360, available.height())));
  QPoint detachedTopLeft = tabAreaGlobal.center() - QPoint(detachedSize.width() / 2, detachedSize.height() / 2);
  detachedTopLeft.setX(std::clamp(detachedTopLeft.x(), available.left(), available.right() - detachedSize.width() + 1));
  detachedTopLeft.setY(std::clamp(detachedTopLeft.y(), available.top(), available.bottom() - detachedSize.height() + 1));
  QRect detachedGeometry(detachedTopLeft, detachedSize);
  if (const auto saved = window->lastDetachedGeometry(); saved && saved->isValid()) {
    // Reuse the last detached position unless that screen has gone away.
    if (QScreen* savedScreen = QGuiApplication::screenAt(saved->center())) {
      if (savedScreen->availableGeometry().intersects(*saved)) {
        detachedGeometry = *saved;
      }
    }
  }

  const int index = embeddedGraphTabIndex(window);
  if (index >= 0) {
    figureTabs_->removeTab(index);
  }

  window->hide();
  window->setParent(nullptr);
  window->setWindowFlags(Qt::Window);
  window->setDockButtonVisible(true);
  window->setGeometry(detachedGeometry);
  window->show();
  focusWindow(window);
  updateFigureTabControls();
}

void MainWindow::detachCurrentGraphTab() {
  if (!figureTabs_) {
    return;
  }
  auto* graph = qobject_cast<SignalGraphWindow*>(figureTabs_->currentWidget());
  if (!graph) {
    return;
  }
  detachGraphWindow(graph);
}

void MainWindow::showFigureTabMenu(int index) {
  if (!figureTabs_ || index < 0 || index >= figureTabs_->count()) {
    return;
  }
  QPointer<SignalGraphWindow> graph = qobject_cast<SignalGraphWindow*>(figureTabs_->widget(index));
  if (!graph) {
    return;
  }

  QMenu menu(this);
  // Save to .wav is a placeholder until implemented.
  QAction* saveWavAction = menu.addAction(QStringLiteral("Save to .wav"));
  saveWavAction->setEnabled(false);
  QAction* spectrogramAction = menu.addAction(QStringLiteral("Spectrogram"));
  spectrogramAction->setCheckable(true);
  spectrogramAction->setChecked(graph->spectrogramVisible());
  spectrogramAction->setEnabled(graph->spectrogramAvailable());
  QAction* spectrumAction = menu.addAction(QStringLiteral("Spectrum"));
  spectrumAction->setCheckable(true);
  spectrumAction->setChecked(graph->spectrumVisible());
  spectrumAction->setEnabled(graph->spectrumAvailable());
  menu.addSeparator();
  QAction* detachAction = menu.addAction(QStringLiteral("Detach"));
  QAction* closeAction = menu.addAction(QStringLiteral("Close"));

  QTabBar* bar = figureTabs_->tabBar();
  QAction* chosen = menu.exec(bar->mapToGlobal(bar->tabRect(index).bottomLeft()));
  if (!chosen || !graph) {
    return;
  }
  if (chosen == spectrumAction) {
    graph->setSpectrumVisible(!graph->spectrumVisible());
  } else if (chosen == spectrogramAction) {
    graph->setSpectrogramVisible(!graph->spectrogramVisible());
  } else if (chosen == detachAction) {
    detachGraphWindow(graph);
  } else if (chosen == closeAction) {
    graph->close();
  }
}

void MainWindow::updateFigureTabControls() {
  if (detachFigureButton_) {
    detachFigureButton_->setEnabled(figureTabs_ && figureTabs_->currentWidget() != nullptr);
  }
}

SignalGraphWindow* MainWindow::findSignalGraphWindow(const QString& varName, auxContext* scope) const {
  for (auto it = scopedWindows_.rbegin(); it != scopedWindows_.rend(); ++it) {
    if (it->kind != WindowKind::Graph || it->scope != scope || it->varName != varName || !it->window) {
      continue;
    }
    if (auto* g = qobject_cast<SignalGraphWindow*>(it->window.data())) {
      return g;
    }
  }
  return nullptr;
}

SignalGraphWindow* MainWindow::graphWindowForHandle(std::uint64_t handleId) const {
  if (auto* owner = graphicsManager_.findFigureById(handleId)) {
    return owner;
  }
  if (auto* owner = graphicsManager_.findAxesOwner(handleId)) {
    return owner;
  }
  for (auto it = scopedWindows_.rbegin(); it != scopedWindows_.rend(); ++it) {
    if (it->kind != WindowKind::Graph || !it->window) {
      continue;
    }
    if (auto* g = qobject_cast<SignalGraphWindow*>(it->window.data())) {
      if (g->graphicsModel().containsAxes(handleId) ||
          g->graphicsModel().containsLine(handleId) ||
          g->graphicsModel().containsText(handleId)) {
        return g;
      }
    }
  }
  return nullptr;
}

std::optional<std::uint64_t> MainWindow::graphicsHandleIdForVariable(const QString& varName) const {
  if (varName.isEmpty()) {
    return std::nullopt;
  }
  const auto scalar = engine_.getScalarValue(varName.toStdString());
  if (!scalar.has_value()) {
    return std::nullopt;
  }
  const auto rounded = static_cast<long long>(std::llround(*scalar));
  if (rounded <= 0 || std::fabs(*scalar - static_cast<double>(rounded)) > 1e-9) {
    return std::nullopt;
  }
  const auto handleId = static_cast<std::uint64_t>(rounded);
  return graphWindowForHandle(handleId) ? std::optional<std::uint64_t>(handleId) : std::nullopt;
}

std::optional<std::vector<std::uint64_t>> MainWindow::graphicsHandleReferenceIds(std::uint64_t handleId, const QString& prop) const {
  SignalGraphWindow* owner = graphWindowForHandle(handleId);
  if (!owner) {
    return std::nullopt;
  }

  const auto& model = owner->graphicsModel();
  const QString key = prop.trimmed().toLower();

  auto commonRefs = [&](const GraphicsObjectCommon& common) -> std::optional<std::vector<std::uint64_t>> {
    if (key == "parent") {
      return std::vector<std::uint64_t>(common.parentId == 0 ? 0 : 1, common.parentId);
    }
    if (key == "children") {
      return common.children;
    }
    return std::nullopt;
  };

  if (handleId == model.figure().common.id) {
    if (key == "axes") {
      std::vector<std::uint64_t> ids;
      ids.reserve(model.axes().size());
      for (const auto& axes : model.axes()) {
        ids.push_back(axes.common.id);
      }
      return ids;
    }
    return commonRefs(model.figure().common);
  }
  if (const auto axes = std::find_if(model.axes().begin(), model.axes().end(), [handleId](const GraphicsAxesHandle& ax) {
        return ax.common.id == handleId;
      }); axes != model.axes().end()) {
    return commonRefs(axes->common);
  }
  if (const auto* line = model.lineById(handleId)) {
    return commonRefs(line->common);
  }
  for (const auto& text : model.texts()) {
    if (text.common.id == handleId) {
      return commonRefs(text.common);
    }
  }
  return std::nullopt;
}

std::optional<std::vector<std::uint64_t>> MainWindow::graphicsHandlePathIds(const QString& path) const {
  if (path.isEmpty()) {
    return std::nullopt;
  }

  if (path == "gcf") {
    const auto id = graphicsManager_.currentFigureId();
    return id == 0 ? std::vector<std::uint64_t>{} : std::vector<std::uint64_t>{id};
  }

  if (path == "gca") {
    const auto id = graphicsManager_.currentAxesId();
    return id == 0 ? std::vector<std::uint64_t>{} : std::vector<std::uint64_t>{id};
  }

  const int paren = path.lastIndexOf('(');
  if (paren > 0 && path.endsWith(')')) {
    bool ok = false;
    const int oneBased = path.mid(paren + 1, path.size() - paren - 2).toInt(&ok);
    if (!ok || oneBased <= 0) {
      return std::nullopt;
    }
    const auto baseIds = graphicsHandlePathIds(path.left(paren));
    if (!baseIds.has_value()) {
      return std::nullopt;
    }
    const size_t index = static_cast<size_t>(oneBased - 1);
    if (index >= baseIds->size()) {
      return std::vector<std::uint64_t>{};
    }
    return std::vector<std::uint64_t>{(*baseIds)[index]};
  }

  const int brace = path.lastIndexOf('{');
  if (brace > 0 && path.endsWith('}')) {
    bool ok = false;
    const int oneBased = path.mid(brace + 1, path.size() - brace - 2).toInt(&ok);
    if (!ok || oneBased <= 0) {
      return std::nullopt;
    }
    const auto baseIds = graphicsHandlePathIds(path.left(brace));
    if (!baseIds.has_value()) {
      return std::nullopt;
    }
    const size_t index = static_cast<size_t>(oneBased - 1);
    if (index >= baseIds->size()) {
      return std::vector<std::uint64_t>{};
    }
    return std::vector<std::uint64_t>{(*baseIds)[index]};
  }

  if (const auto handleId = graphicsHandleIdForVariable(path); handleId.has_value()) {
    return std::vector<std::uint64_t>{*handleId};
  }

  if (isSimpleIdentifier(path)) {
    const auto type = engine_.getValueType(path.toStdString());
    if (type.has_value() && (*type & kDisplayTypebitHandle) != 0) {
      if (const auto values = engine_.getNumericVector(path.toStdString()); values.has_value()) {
        std::vector<std::uint64_t> ids;
        ids.reserve(static_cast<size_t>(values->size()));
        for (double value : *values) {
          const double rounded = std::llround(value);
          if (rounded <= 0 || std::fabs(value - rounded) > 1e-9) {
            return std::nullopt;
          }
          const auto id = static_cast<std::uint64_t>(rounded);
          if (!graphWindowForHandle(id)) return std::nullopt;
          ids.push_back(id);
        }
        return ids;
      }
    }
  }

  const int dot = path.lastIndexOf('.');
  if (dot <= 0) {
    return std::nullopt;
  }
  const QString root = path.left(dot);
  const QString prop = path.mid(dot + 1);
  const auto rootIds = graphicsHandlePathIds(root);
  if (!rootIds.has_value() || rootIds->size() != 1) {
    return std::nullopt;
  }
  return graphicsHandleReferenceIds(rootIds->front(), prop);
}

std::vector<VarSnapshot> MainWindow::graphicsHandleMembersForId(std::uint64_t handleId) const {
  std::vector<VarSnapshot> out;

  auto makeSnapshot = [&](const QString& name, const QString& typeTag, const QString& size, const QString& preview) {
    VarSnapshot snap;
    snap.name = name.toStdString();
    snap.typeTag = typeTag.toStdString();
    snap.size = size.toStdString();
    snap.preview = preview.toStdString();
    return snap;
  };

  const QString typeValue = graphicsHandleProperty(handleId, QStringLiteral("type"));
  if (typeValue.startsWith(QStringLiteral("Error:"))) {
    return out;
  }

  const QString typeName = unquoteStringLiteral(typeValue);
  out.push_back(makeSnapshot(QStringLiteral("type"), QStringLiteral("TEXT"), QStringLiteral("1"), typeValue));
  out.push_back(makeSnapshot(QStringLiteral("pos"), QStringLiteral("VECT"), QStringLiteral("4"), graphicsHandleProperty(handleId, QStringLiteral("pos"))));
  out.push_back(makeSnapshot(QStringLiteral("color"), QStringLiteral("VECT"), QStringLiteral("3"), graphicsHandleProperty(handleId, QStringLiteral("color"))));
  out.push_back(makeSnapshot(QStringLiteral("visible"), QStringLiteral("SCLR"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("visible"))));

  if (const auto parentIds = graphicsHandleReferenceIds(handleId, QStringLiteral("parent")); parentIds.has_value()) {
    const QString size = QString::number(parentIds->size());
    const QString preview = parentIds->empty() ? QStringLiteral("[]") : graphicsHandleProperty(handleId, QStringLiteral("parent"));
    out.push_back(makeSnapshot(QStringLiteral("parent"), QStringLiteral("HNDL"), size, preview));
  }
  if (const auto childIds = graphicsHandleReferenceIds(handleId, QStringLiteral("children")); childIds.has_value()) {
    out.push_back(makeSnapshot(QStringLiteral("children"), QStringLiteral("HNDL"),
                               QString::number(childIds->size()),
                               graphicsHandleProperty(handleId, QStringLiteral("children"))));
  }
  if (typeName == "figure") {
    if (const auto axesIds = graphicsHandleReferenceIds(handleId, QStringLiteral("axes")); axesIds.has_value()) {
      out.push_back(makeSnapshot(QStringLiteral("axes"), QStringLiteral("HNDL"),
                                 QString::number(axesIds->size()),
                                 graphicsHandleProperty(handleId, QStringLiteral("axes"))));
    }
    const QString selrange = graphicsHandleProperty(handleId, QStringLiteral("selrange"));
    if (!selrange.startsWith(QStringLiteral("Error:"))) {
      out.push_back(makeSnapshot(QStringLiteral("selrange"), QStringLiteral("VECT"), QStringLiteral("2"), selrange));
    }
  }

  if (typeName == "axes") {
    out.push_back(makeSnapshot(QStringLiteral("box"), QStringLiteral("SCLR"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("box"))));
    out.push_back(makeSnapshot(QStringLiteral("linewidth"), QStringLiteral("SCLR"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("linewidth"))));
    out.push_back(makeSnapshot(QStringLiteral("xlim"), QStringLiteral("VECT"), QStringLiteral("2"), graphicsHandleProperty(handleId, QStringLiteral("xlim"))));
    out.push_back(makeSnapshot(QStringLiteral("ylim"), QStringLiteral("VECT"), QStringLiteral("2"), graphicsHandleProperty(handleId, QStringLiteral("ylim"))));
    out.push_back(makeSnapshot(QStringLiteral("selrange"), QStringLiteral("VECT"), QStringLiteral("2"), graphicsHandleProperty(handleId, QStringLiteral("selrange"))));
    out.push_back(makeSnapshot(QStringLiteral("fontname"), QStringLiteral("TEXT"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("fontname"))));
    out.push_back(makeSnapshot(QStringLiteral("fontsize"), QStringLiteral("SCLR"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("fontsize"))));
    out.push_back(makeSnapshot(QStringLiteral("xscale"), QStringLiteral("TEXT"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("xscale"))));
    out.push_back(makeSnapshot(QStringLiteral("yscale"), QStringLiteral("TEXT"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("yscale"))));
    out.push_back(makeSnapshot(QStringLiteral("xgrid"), QStringLiteral("SCLR"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("xgrid"))));
    out.push_back(makeSnapshot(QStringLiteral("ygrid"), QStringLiteral("SCLR"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("ygrid"))));
  } else if (typeName == "line") {
    out.push_back(makeSnapshot(QStringLiteral("xdata"), QStringLiteral("VECT"), QStringLiteral("?"), graphicsHandleProperty(handleId, QStringLiteral("xdata"))));
    out.push_back(makeSnapshot(QStringLiteral("ydata"), QStringLiteral("VECT"), QStringLiteral("?"), graphicsHandleProperty(handleId, QStringLiteral("ydata"))));
    out.push_back(makeSnapshot(QStringLiteral("linewidth"), QStringLiteral("SCLR"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("linewidth"))));
    out.push_back(makeSnapshot(QStringLiteral("linestyle"), QStringLiteral("TEXT"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("linestyle"))));
    out.push_back(makeSnapshot(QStringLiteral("marker"), QStringLiteral("TEXT"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("marker"))));
    out.push_back(makeSnapshot(QStringLiteral("markersize"), QStringLiteral("SCLR"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("markersize"))));
  } else if (typeName == "text") {
    out.push_back(makeSnapshot(QStringLiteral("fontname"), QStringLiteral("TEXT"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("fontname"))));
    out.push_back(makeSnapshot(QStringLiteral("fontsize"), QStringLiteral("SCLR"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("fontsize"))));
    out.push_back(makeSnapshot(QStringLiteral("string"), QStringLiteral("TEXT"), QStringLiteral("1"), graphicsHandleProperty(handleId, QStringLiteral("string"))));
  }

  return out;
}

std::vector<VarSnapshot> MainWindow::graphicsHandleArrayMembers(const std::vector<std::uint64_t>& ids) const {
  std::vector<VarSnapshot> out;
  out.reserve(ids.size());
  for (size_t i = 0; i < ids.size(); ++i) {
    VarSnapshot snap;
    snap.name = std::to_string(i + 1);
    snap.typeTag = "HNDL";
    snap.size = "1";
    snap.preview = QString::number(ids[i]).toStdString();
    out.push_back(std::move(snap));
  }
  return out;
}

QString MainWindow::graphicsHandleProperty(std::uint64_t handleId, const QString& prop) const {
  SignalGraphWindow* owner = graphWindowForHandle(handleId);
  if (!owner) {
    return QString("Error: graphics handle not found: %1").arg(handleId);
  }

  const auto& model = owner->graphicsModel();
  const QString key = prop.trimmed().toLower();
  const auto figureId = model.figure().common.id;

  auto commonGetter = [&](const GraphicsObjectCommon& common) -> QString {
    if (key == "pos") return formatDoubleArray4(common.pos);
    if (key == "color") return formatColor(common.color);
    if (key == "visible") return common.visible ? QStringLiteral("1") : QStringLiteral("0");
    if (key == "parent") return common.parentId == 0 ? QStringLiteral("[]") : QString::number(common.parentId);
    if (key == "children") return formatChildren(common.children);
    return QString();
  };

  if (handleId == figureId) {
    const auto& fig = model.figure();
    if (key == "type") return QStringLiteral("\"figure\"");
    if (key == "pos") return formatDoubleArray4(owner->currentFigurePos());
    if (key == "axes") {
      std::vector<std::uint64_t> ids;
      ids.reserve(model.axes().size());
      for (const auto& axes : model.axes()) {
        ids.push_back(axes.common.id);
      }
      return formatChildren(ids);
    }
    if (key == "selrange") {
      return formatSelectedRange(owner->selectedRangeCapture());
    }
    if (const QString value = commonGetter(fig.common); !value.isEmpty()) return value;
    return QString("Error: unsupported figure property: %1").arg(prop);
  }
  if (const auto axes = std::find_if(model.axes().begin(), model.axes().end(), [handleId](const GraphicsAxesHandle& ax) {
        return ax.common.id == handleId;
      }); axes != model.axes().end()) {
    if (key == "type") return QStringLiteral("\"axes\"");
    if (const QString value = commonGetter(axes->common); !value.isEmpty()) return value;
    if (key == "box") return axes->box ? QStringLiteral("1") : QStringLiteral("0");
    if (key == "linewidth") return QString::number(axes->lineWidth);
    if (key == "xlim") return formatDoubleArray2(axes->xlim);
    if (key == "ylim") return formatDoubleArray2(axes->ylim);
    if (key == "selrange") return formatSelectedRange(owner->selectedRangeCapture(handleId));
    if (key == "fontname") return QString("\"%1\"").arg(axes->fontName);
    if (key == "fontsize") return QString::number(axes->fontSize);
    if (key == "xscale") return QString("\"%1\"").arg(axes->xscale);
    if (key == "yscale") return QString("\"%1\"").arg(axes->yscale);
    if (key == "xgrid") return axes->xgrid ? QStringLiteral("1") : QStringLiteral("0");
    if (key == "ygrid") return axes->ygrid ? QStringLiteral("1") : QStringLiteral("0");
    return QString("Error: unsupported axes property: %1").arg(prop);
  }
  if (const auto* line = model.lineById(handleId)) {
    if (key == "type") return QStringLiteral("\"line\"");
    if (const QString value = commonGetter(line->common); !value.isEmpty()) return value;
    if (key == "xdata") return formatDoubleVector(line->xdata);
    if (key == "ydata") return formatDoubleVector(line->ydata);
    if (key == "linewidth") return QString::number(line->lineWidth);
    if (key == "linestyle") return QString("\"%1\"").arg(line->lineStyle);
    if (key == "marker") return QString("\"%1\"").arg(line->marker);
    if (key == "markersize") return QString::number(line->markerSize);
    return QString("Error: unsupported line property: %1").arg(prop);
  }
  if (const auto& texts = model.texts(); std::any_of(texts.begin(), texts.end(), [handleId](const GraphicsTextHandle& text) {
        return text.common.id == handleId;
      })) {
    const auto* text = [&]() -> const GraphicsTextHandle* {
      for (const auto& item : texts) {
        if (item.common.id == handleId) return &item;
      }
      return nullptr;
    }();
    if (!text) {
      return QString("Error: graphics handle not found: %1").arg(handleId);
    }
    if (key == "type") return QStringLiteral("\"text\"");
    if (const QString value = commonGetter(text->common); !value.isEmpty()) return value;
    if (key == "fontname") return QString("\"%1\"").arg(text->fontName);
    if (key == "fontsize") return QString::number(text->fontSize);
    if (key == "string") return QString("\"%1\"").arg(text->stringValue);
    return QString("Error: unsupported text property: %1").arg(prop);
  }
  return QString("Error: graphics handle not found: %1").arg(handleId);
}

QString MainWindow::graphicsHandleDump(std::uint64_t handleId) const {
  const QString typeValue = graphicsHandleProperty(handleId, QStringLiteral("type"));
  if (typeValue.startsWith(QStringLiteral("Error:"))) {
    return typeValue;
  }

  const QString typeName = unquoteStringLiteral(typeValue);
  QStringList props = {
      QStringLiteral("type"),
      QStringLiteral("pos"),
      QStringLiteral("color"),
      QStringLiteral("visible"),
      QStringLiteral("parent"),
      QStringLiteral("children"),
  };
  if (typeName == "axes") {
    props << QStringLiteral("box") << QStringLiteral("linewidth") << QStringLiteral("xlim")
          << QStringLiteral("ylim") << QStringLiteral("selrange") << QStringLiteral("fontname")
          << QStringLiteral("fontsize") << QStringLiteral("xscale") << QStringLiteral("yscale") << QStringLiteral("xgrid")
          << QStringLiteral("ygrid");
  } else if (typeName == "figure") {
    props << QStringLiteral("axes");
    const QString selrange = graphicsHandleProperty(handleId, QStringLiteral("selrange"));
    if (!selrange.startsWith(QStringLiteral("Error:"))) {
      props << QStringLiteral("selrange");
    }
  } else if (typeName == "line") {
    props << QStringLiteral("xdata") << QStringLiteral("ydata") << QStringLiteral("linewidth")
          << QStringLiteral("linestyle") << QStringLiteral("marker") << QStringLiteral("markersize");
  } else if (typeName == "text") {
    props << QStringLiteral("fontname") << QStringLiteral("fontsize") << QStringLiteral("string");
  }

  QString out = QString("type = 0x%1, [Handle] %2\n")
                    .arg(QString::number(kDisplayTypebitHandle, 16).rightJustified(4, QLatin1Char('0')))
                    .arg(handleId);
  for (const QString& property : props) {
    out += QString(".%1 = %2").arg(property, graphicsHandleProperty(handleId, property));
    if (property != props.back()) {
      out += QLatin1Char('\n');
    }
  }
  return out;
}

void MainWindow::focusWindow(QWidget* window) const {
  if (!window) {
    return;
  }
  if (auto* graph = qobject_cast<SignalGraphWindow*>(window); graph && embeddedGraphTabIndex(graph) >= 0) {
    figureTabs_->setCurrentWidget(graph);
    graph->show();
    graph->setFocus(Qt::OtherFocusReason);
    if (!suppressWindowActivation_) {
      const_cast<MainWindow*>(this)->show();
      const_cast<MainWindow*>(this)->raise();
      const_cast<MainWindow*>(this)->activateWindow();
    }
    return;
  }
  if (window->isMinimized()) {
    window->showNormal();
  } else {
    window->show();
  }
  if (suppressWindowActivation_) {
    return;
  }
  window->raise();
  window->activateWindow();
}

void MainWindow::reconcileScopedWindows() {
  graphicsManager_.reconcile();
  const auto names = engine_.variableNames();
  std::unordered_set<std::string> activeNames(names.begin(), names.end());

  const auto currentScope = engine_.activeContext();
  for (auto it = scopedWindows_.begin(); it != scopedWindows_.end();) {
    if (!it->window) {
      it = scopedWindows_.erase(it);
      continue;
    }

    // Close windows for variables removed from their own scope.
    const std::string fullName = it->varName.toStdString();
    size_t rootPos = fullName.find('.');
    const size_t cellPos = fullName.find('{');
    if (cellPos != std::string::npos && (rootPos == std::string::npos || cellPos < rootPos)) {
      rootPos = cellPos;
    }
    const std::string rootName = rootPos == std::string::npos ? fullName : fullName.substr(0, rootPos);
    if (it->variableBacked && it->scope == currentScope && activeNames.find(rootName) == activeNames.end()) {
      if (it->window) {
        it->window->close();
      }
      it = scopedWindows_.erase(it);
      continue;
    }

    // Child scope ended: close child windows when main scope resumes.
    if (!engine_.isPaused() && it->scope != currentScope) {
      if (it->window) {
        it->window->close();
      }
      it = scopedWindows_.erase(it);
      continue;
    }

    if (auto* g = qobject_cast<SignalGraphWindow*>(it->window.data())) {
      g->setWorkspaceActive(it->scope == currentScope);
      if (it->scope == currentScope) {
        auto sig = engine_.getSignalData(it->varName.toStdString());
        if (sig) {
          g->updateData(graphSignalDataForDisplay(sig));
        }
      }
    } else if (auto* table = qobject_cast<SignalTableWindow*>(it->window.data())) {
      table->setEnabled(it->scope == currentScope);
      if (it->scope == currentScope) {
        auto sig = engine_.getSignalData(it->varName.toStdString());
        if (sig) {
          table->updateData(*sig);
        }
      }
    } else {
      it->window->setEnabled(it->scope == currentScope);
    }

    ++it;
  }
  emit runtimeHandleMembersChanged();
}

std::vector<QWidget*> MainWindow::focusableScopedWindows(std::optional<WindowKind> kind) const {
  std::vector<QWidget*> out;
  const auto currentScope = engine_.activeContext();
  out.reserve(scopedWindows_.size());
  for (const auto& entry : scopedWindows_) {
    if (!entry.window || entry.scope != currentScope) {
      continue;
    }
    if (kind.has_value() && entry.kind != *kind) {
      continue;
    }
    out.push_back(entry.window.data());
  }
  return out;
}

void MainWindow::focusScopedWindowByOffset(int delta, std::optional<WindowKind> kind) {
  if (delta == 0) {
    return;
  }
  reconcileScopedWindows();
  const auto windows = focusableScopedWindows(kind);
  if (windows.empty()) {
    return;
  }

  QWidget* current = QApplication::activeWindow();
  auto currentIt = std::find(windows.begin(), windows.end(), current);
  if (currentIt == windows.end() && lastFocusedScopedWindow_) {
    currentIt = std::find(windows.begin(), windows.end(), lastFocusedScopedWindow_.data());
  }

  int currentIndex = 0;
  if (currentIt != windows.end()) {
    currentIndex = static_cast<int>(std::distance(windows.begin(), currentIt));
  }

  const int n = static_cast<int>(windows.size());
  const int next = ((currentIndex + delta) % n + n) % n;
  focusWindow(windows[static_cast<size_t>(next)]);
}

void MainWindow::focusScopedWindowByIndex(int oneBasedIndex) {
  if (oneBasedIndex < 1) {
    return;
  }
  reconcileScopedWindows();
  const auto windows = focusableScopedWindows();
  if (oneBasedIndex > static_cast<int>(windows.size())) {
    return;
  }
  focusWindow(windows[static_cast<size_t>(oneBasedIndex - 1)]);
}

void MainWindow::toggleLastTwoScopedWindows() {
  reconcileScopedWindows();
  if (!lastFocusedScopedWindow_ || !prevFocusedScopedWindow_) {
    return;
  }
  QWidget* active = QApplication::activeWindow();
  if (active == lastFocusedScopedWindow_.data()) {
    focusWindow(prevFocusedScopedWindow_.data());
  } else {
    focusWindow(lastFocusedScopedWindow_.data());
  }
}

void MainWindow::closeAllScopedWindowsInCurrentScope() {
  reconcileScopedWindows();
  const auto currentScope = engine_.activeContext();
  std::vector<QWidget*> toClose;
  toClose.reserve(scopedWindows_.size());
  for (const auto& entry : scopedWindows_) {
    if (entry.window && entry.scope == currentScope) {
      toClose.push_back(entry.window.data());
    }
  }
  for (QWidget* w : toClose) {
    if (w) {
      w->close();
    }
  }
  reconcileScopedWindows();
}

void MainWindow::closeAllScopedWindows() {
  reconcileScopedWindows();
  std::vector<QWidget*> toClose;
  toClose.reserve(scopedWindows_.size());
  for (const auto& entry : scopedWindows_) {
    if (entry.window) {
      toClose.push_back(entry.window.data());
    }
  }
  for (QWidget* w : toClose) {
    if (w) {
      w->close();
    }
  }
  reconcileScopedWindows();
}

void MainWindow::noteScopedWindowFocus(QWidget* window) {
  if (!window) {
    return;
  }
  if (auto* graphWindow = qobject_cast<SignalGraphWindow*>(window)) {
    graphicsManager_.markFocused(graphWindow);
  }
  const auto currentScope = engine_.activeContext();
  auto it = std::find_if(scopedWindows_.begin(), scopedWindows_.end(), [window, currentScope](const ScopedWindow& entry) {
    return entry.window.data() == window && entry.scope == currentScope;
  });
  if (it == scopedWindows_.end()) {
    return;
  }
  if (lastFocusedScopedWindow_ == window) {
    return;
  }
  prevFocusedScopedWindow_ = lastFocusedScopedWindow_;
  lastFocusedScopedWindow_ = window;
}

bool MainWindow::variableSupportsSignalDisplay(const QString& varName) const {
  return engine_.hasSignalData(varName.toStdString());
}

bool MainWindow::variableIsAudio(const QString& varName) const {
  return engine_.isAudioVar(varName.toStdString());
}

bool MainWindow::variableIsString(const QString& varName) const {
  return engine_.isStringVar(varName.toStdString());
}

bool MainWindow::variableIsBinary(const QString& varName) const {
  return engine_.isBinaryVar(varName.toStdString());
}

bool MainWindow::variableIsStruct(const QString& varName) const {
  return engine_.isStructVar(varName.toStdString());
}

bool MainWindow::variableIsCell(const QString& varName) const {
  return engine_.isCellVar(varName.toStdString());
}

void MainWindow::handleDebugAction(auxDebugAction action) {
  reloadCurrentUdfIfStale("Reloaded after external edit");
  std::string output;
  engine_.debugResume(action, &output);
  if (!output.empty()) {
    appendConsoleMessage(QString::fromStdString(output).trimmed());
  }
  refreshVariables();
  refreshDebugView();
  reconcileScopedWindows();
}

void MainWindow::showSettingsDialog() {
  const RuntimeSettingsSnapshot cfg = engine_.runtimeSettings();
  QDialog dialog(this);
  dialog.setWindowTitle("Runtime Settings");
  dialog.resize(620, 460);

  auto* layout = new QVBoxLayout(&dialog);
  auto* form = new QFormLayout();

  auto* sampleRateSpin = new QSpinBox(&dialog);
  sampleRateSpin->setRange(1, 384000);
  sampleRateSpin->setValue(std::max(1, cfg.sampleRate));

  auto* limitXSpin = new QSpinBox(&dialog);
  limitXSpin->setRange(0, 1000000);
  limitXSpin->setValue(std::max(0, cfg.displayLimitX));

  auto* limitYSpin = new QSpinBox(&dialog);
  limitYSpin->setRange(0, 1000000);
  limitYSpin->setValue(std::max(0, cfg.displayLimitY));

  auto* limitBytesSpin = new QSpinBox(&dialog);
  limitBytesSpin->setRange(0, 100000000);
  limitBytesSpin->setValue(std::max(0, cfg.displayLimitBytes));

  auto* limitStrSpin = new QSpinBox(&dialog);
  limitStrSpin->setRange(0, 100000000);
  limitStrSpin->setValue(std::max(0, cfg.displayLimitStr));

  auto* precisionSpin = new QSpinBox(&dialog);
  precisionSpin->setRange(0, 20);
  precisionSpin->setValue(std::max(0, cfg.displayPrecision));

  auto* asyncCapturePollSpin = new QSpinBox(&dialog);
  asyncCapturePollSpin->setRange(kMinAsyncCapturePollMs, kMaxAsyncCapturePollMs);
  asyncCapturePollSpin->setSuffix(" ms");
  asyncCapturePollSpin->setValue(std::clamp(asyncCapturePollMs_,
                                            kMinAsyncCapturePollMs,
                                            kMaxAsyncCapturePollMs));

  auto* udfPathsEdit = new QPlainTextEdit(&dialog);
  QStringList pathLines;
  for (const std::string& p : cfg.udfPaths) {
    pathLines.push_back(QString::fromStdString(p));
  }
  udfPathsEdit->setPlainText(pathLines.join("\n"));
  udfPathsEdit->setPlaceholderText("One path per line");

  auto* audioColumnsGroup = new QGroupBox("Audio Object Columns", &dialog);
  auto* audioColumnsLayout = new QVBoxLayout(audioColumnsGroup);
  auto* nameColumnCheck = new QCheckBox("Name", audioColumnsGroup);
  auto* channelsColumnCheck = new QCheckBox("Chan", audioColumnsGroup);
  auto* rmsColumnCheck = new QCheckBox("dBRMS", audioColumnsGroup);
  auto* sizeColumnCheck = new QCheckBox("Size", audioColumnsGroup);
  auto* intervalsColumnCheck = new QCheckBox("Signal Intervals", audioColumnsGroup);
  auto* durationsColumnCheck = new QCheckBox("Durations", audioColumnsGroup);
  nameColumnCheck->setChecked(audioColumnVisible_[AudioColumnName]);
  channelsColumnCheck->setChecked(audioColumnVisible_[AudioColumnChannels]);
  rmsColumnCheck->setChecked(audioColumnVisible_[AudioColumnRms]);
  sizeColumnCheck->setChecked(audioColumnVisible_[AudioColumnSize]);
  intervalsColumnCheck->setChecked(audioColumnVisible_[AudioColumnIntervals]);
  durationsColumnCheck->setChecked(audioColumnVisible_[AudioColumnDurations]);
  audioColumnsLayout->addWidget(nameColumnCheck);
  audioColumnsLayout->addWidget(channelsColumnCheck);
  audioColumnsLayout->addWidget(rmsColumnCheck);
  audioColumnsLayout->addWidget(sizeColumnCheck);
  audioColumnsLayout->addWidget(intervalsColumnCheck);
  audioColumnsLayout->addWidget(durationsColumnCheck);

  form->addRow("Sampling Rate", sampleRateSpin);
  form->addRow("Display Limit X", limitXSpin);
  form->addRow("Display Limit Y", limitYSpin);
  form->addRow("Display Limit Bytes", limitBytesSpin);
  form->addRow("Display Limit String", limitStrSpin);
  form->addRow("Display Precision", precisionSpin);
  form->addRow("Callback Capture Poll", asyncCapturePollSpin);
  form->addRow("UDF Paths (one per line)", udfPathsEdit);
  layout->addLayout(form);
  layout->addWidget(audioColumnsGroup);

  auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
  layout->addWidget(buttons);
  connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
  connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

  if (dialog.exec() != QDialog::Accepted) {
    return;
  }

  RuntimeSettingsSnapshot next = cfg;
  const int nextAsyncCapturePollMs = asyncCapturePollSpin->value();
  next.sampleRate = sampleRateSpin->value();
  next.displayLimitX = limitXSpin->value();
  next.displayLimitY = limitYSpin->value();
  next.displayLimitBytes = limitBytesSpin->value();
  next.displayLimitStr = limitStrSpin->value();
  next.displayPrecision = precisionSpin->value();

  next.udfPaths.clear();
  QSet<QString> seen;
  const QStringList rawLines = udfPathsEdit->toPlainText().split('\n');
  for (QString line : rawLines) {
    line = line.trimmed();
    if (line.isEmpty() || seen.contains(line)) {
      continue;
    }
    seen.insert(line);
    next.udfPaths.push_back(line.toStdString());
  }

  std::string err;
  if (!engine_.applyRuntimeSettings(next, err)) {
    QMessageBox::warning(this, "Settings", QString::fromStdString(err));
    return;
  }

  asyncCapturePollMs_ = nextAsyncCapturePollMs;
  if (asyncPollTimer_) {
    asyncPollTimer_->setInterval(asyncCapturePollMs_);
  }
  audioColumnVisible_[AudioColumnName] = nameColumnCheck->isChecked();
  audioColumnVisible_[AudioColumnChannels] = channelsColumnCheck->isChecked();
  audioColumnVisible_[AudioColumnRms] = rmsColumnCheck->isChecked();
  audioColumnVisible_[AudioColumnSize] = sizeColumnCheck->isChecked();
  audioColumnVisible_[AudioColumnIntervals] = intervalsColumnCheck->isChecked();
  audioColumnVisible_[AudioColumnDurations] = durationsColumnCheck->isChecked();
  applyAudioColumnVisibility();
  savePersistedRuntimeSettings();
  refreshVariables();
  statusBar()->showMessage("Runtime settings updated.", 2500);
}

void MainWindow::showAboutDialog() {
  QString auxeVersion = QString::fromStdString(engine_.engineVersion());
  if (auxeVersion.trimmed().isEmpty()) {
    auxeVersion = AUXE_VERSION;
  }
  const QString aboutText =
      QString("%1\nVersion: %2\nCommit: %3\nBuild time: %4\n\nauxe\nVersion: %5\nCommit: %6")
          .arg(AUXLAB2_APP_NAME)
          .arg(AUXLAB2_VERSION)
          .arg(AUXLAB2_GIT_HASH)
          .arg(AUXLAB2_BUILD_DATETIME)
          .arg(auxeVersion)
          .arg(AUXE_GIT_HASH);
  QMessageBox::about(this, "About auxlab2", aboutText);
}
