#include <QRegularExpression>
#include "AuxEngineFacade.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <atomic>
#include <cctype>
#include <filesystem>
#include <iostream>
#include <iomanip>
#include <limits>
#include <sstream>

#ifdef _WIN32
#include <io.h>
#define AUX_DUP _dup
#define AUX_DUP2 _dup2
#define AUX_FILENO _fileno
#define AUX_CLOSE _close
#else
#include <unistd.h>
#define AUX_DUP dup
#define AUX_DUP2 dup2
#define AUX_FILENO fileno
#define AUX_CLOSE close
#endif

namespace {
constexpr double kRmsDbOffset = 3.0103;
}  // namespace

SignalDataPtr buildSignalDataFromAuxObj(AuxObj obj, int defaultSampleRate) {
  if (!obj) {
    return nullptr;
  }

  constexpr uint16_t kTypeComplex = 0x0060;
  const int channels = aux_num_channels(obj);
  if (channels <= 0) {
    return nullptr;
  }

  struct SegmentCopy {
    int startSample = 0;
    std::vector<double> samples;
    std::vector<double> imagSamples;
  };

  SignalData data;
  data.isAudio = aux_is_audio(obj);
  data.isComplex = (aux_type(obj) & kTypeComplex) == kTypeComplex;
  data.sampleRate = 0;
  uint64_t matrixRows = 0;
  uint64_t matrixCols = 0;

  double minStartMs = std::numeric_limits<double>::infinity();
  std::vector<std::vector<SegmentCopy>> byChannel(static_cast<size_t>(channels));

  for (int ch = 0; ch < channels; ++ch) {
    const int segCount = aux_num_segments(obj, ch);
    for (int segIndex = 0; segIndex < segCount; ++segIndex) {
      AuxSignal seg{};
      if (!aux_get_segment(obj, ch, segIndex, seg)) {
        continue;
      }
      minStartMs = std::min(minStartMs, seg.tmark);
      if (seg.fs > 0) {
        data.sampleRate = seg.fs;
      }
      if (!data.isAudio && ch == 0 && segIndex == 0 && seg.nGroups > 0 && seg.nSamples > 0) {
        matrixRows = seg.nGroups;
        matrixCols = seg.nSamples / seg.nGroups;
        if (matrixCols == 0) {
          matrixCols = seg.nSamples;
          matrixRows = 1;
        }
      }

      SegmentCopy copy;
      copy.samples.resize(seg.nSamples);
      if (seg.nSamples > 0) {
        if (data.isComplex && seg.cbuf) {
          copy.imagSamples.resize(seg.nSamples);
          for (uint64_t i = 0; i < seg.nSamples; ++i) {
            copy.samples[static_cast<size_t>(i)] = seg.cbuf[i].real();
            copy.imagSamples[static_cast<size_t>(i)] = seg.cbuf[i].imag();
          }
        } else if (seg.buf) {
          std::copy(seg.buf, seg.buf + seg.nSamples, copy.samples.begin());
        }
      }
      byChannel[static_cast<size_t>(ch)].push_back(std::move(copy));
    }
  }

  if (!std::isfinite(minStartMs)) {
    return nullptr;
  }
  if (data.sampleRate <= 0) {
    data.sampleRate = defaultSampleRate > 0 ? defaultSampleRate : 1;
  }

  int globalTotalSamples = 0;
  for (int ch = 0; ch < channels; ++ch) {
    const int segCount = aux_num_segments(obj, ch);
    for (int segIndex = 0; segIndex < segCount; ++segIndex) {
      AuxSignal seg{};
      if (!aux_get_segment(obj, ch, segIndex, seg)) {
        continue;
      }
      const int startSample = std::max(0, static_cast<int>(std::llround((seg.tmark - minStartMs) * data.sampleRate / 1000.0)));
      byChannel[static_cast<size_t>(ch)][static_cast<size_t>(segIndex)].startSample = startSample;
      globalTotalSamples = std::max(globalTotalSamples, startSample + static_cast<int>(seg.nSamples));
    }
  }

  if (globalTotalSamples <= 0) {
    return nullptr;
  }

  if (!data.isAudio && channels == 1 && matrixRows > 0 && matrixCols > 0 &&
      matrixRows * matrixCols == static_cast<uint64_t>(globalTotalSamples)) {
    data.matrixRows = static_cast<size_t>(matrixRows);
    data.matrixCols = static_cast<size_t>(matrixCols);
  }

  data.channels.reserve(static_cast<size_t>(channels));
  for (int ch = 0; ch < channels; ++ch) {
    ChannelData channel;
    auto& segs = byChannel[static_cast<size_t>(ch)];
    // Common case (a plain wave() with no gaps): exactly one segment that
    // covers the whole channel, so the samples can be moved straight in
    // instead of zero-filling the channel and then copying the segment on
    // top of it -- that's two extra full passes over the buffer avoided.
    const bool singleFullSegment = !data.isComplex && segs.size() == 1 && segs[0].startSample == 0 &&
                                    segs[0].samples.size() == static_cast<size_t>(globalTotalSamples);
    if (singleFullSegment) {
      channel.samples = std::move(segs[0].samples);
      channel.segments.push_back({0, globalTotalSamples});
    } else {
      channel.samples.assign(static_cast<size_t>(globalTotalSamples), 0.0);
      if (data.isComplex) {
        channel.imagSamples.assign(static_cast<size_t>(globalTotalSamples), 0.0);
      }
      for (const auto& seg : segs) {
        if (seg.samples.empty()) {
          continue;
        }
        const size_t start = static_cast<size_t>(std::max(0, seg.startSample));
        if (start >= channel.samples.size()) {
          continue;
        }
        const size_t count = std::min(seg.samples.size(), channel.samples.size() - start);
        std::copy_n(seg.samples.begin(), count, channel.samples.begin() + static_cast<qsizetype>(start));
        if (data.isComplex && !seg.imagSamples.empty()) {
          std::copy_n(seg.imagSamples.begin(), count, channel.imagSamples.begin() + static_cast<qsizetype>(start));
        }
        channel.segments.push_back({static_cast<int>(start), static_cast<int>(count)});
      }
      std::sort(channel.segments.begin(), channel.segments.end(), [](const SignalSegment& lhs, const SignalSegment& rhs) {
        return lhs.startSample < rhs.startSample;
      });
    }
    data.channels.push_back(std::move(channel));
  }

  if (data.isAudio) {
    data.startTimeSec = minStartMs / 1000.0;
  }

  data.fullRmsDb.reserve(data.channels.size());
  for (const auto& channel : data.channels) {
    if (channel.samples.empty()) {
      data.fullRmsDb.push_back(std::numeric_limits<double>::infinity());
      continue;
    }
    long double sumSq = 0.0;
    for (double v : channel.samples) {
      sumSq += static_cast<long double>(v) * static_cast<long double>(v);
    }
    const long double mean = sumSq / static_cast<long double>(channel.samples.size());
    if (mean <= 0.0) {
      data.fullRmsDb.push_back(-std::numeric_limits<double>::infinity());
    } else {
      data.fullRmsDb.push_back(20.0 * std::log10(std::sqrt(static_cast<double>(mean))) + kRmsDbOffset);
    }
  }
  return std::make_shared<const SignalData>(std::move(data));
}

namespace {
constexpr uint16_t kTypeString = 0x0030;
constexpr uint16_t kTypeByte = 0x0050;
constexpr uint16_t kTypeComplex = 0x0060;
constexpr uint16_t kTypeCell = 0x1000;
constexpr uint16_t kTypeStrut = 0x2000;
constexpr uint16_t kTypeHandle = 0x4000;

std::string filterCapturedNoise(std::string s) {
  if (s.empty()) {
    return s;
  }
  std::stringstream input(s);
  std::string line;
  std::string out;
  while (std::getline(input, line)) {
    if (line.find("TSMSendMessageToUIServer: CFMessagePortSendRequest FAILED(-1)") != std::string::npos) {
      continue;
    }
    if (!out.empty()) {
      out.push_back('\n');
    }
    out += line;
  }
  if (!out.empty() && s.back() == '\n') {
    out.push_back('\n');
  }
  return out;
}

std::string trimAscii(std::string s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) {
    return {};
  }
  const auto e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

std::string scalarOnlyPreview(const std::string& preview) {
  std::string p = trimAscii(preview);
  if (p.rfind("type", 0) == 0) {
    const auto comma = p.find(',');
    if (comma != std::string::npos) {
      return trimAscii(p.substr(comma + 1));
    }
  }
  return p;
}

bool isScalarShape(uint16_t type) {
  return (type & 0x000F) == 1;
}

std::string structFaceOnlyPreview(const std::string& preview) {
  std::string p = trimAscii(preview);
  if (p.rfind("{face}", 0) != 0) {
    return p;
  }
  const auto sep = p.find(';');
  const std::string firstSegment = sep == std::string::npos ? p.substr(6) : p.substr(6, sep - 6);
  return scalarOnlyPreview(firstSegment);
}

std::string shortTypeTag(uint16_t type) {
  const bool isComplex = (type & kTypeComplex) == kTypeComplex;
  if ((type & kTypeCell) != 0) {
    return "CELL";
  }
  if ((type & kTypeHandle) != 0) {
    return "HNDL";
  }
  if ((type & kTypeStrut) != 0) {
    return "STRC";
  }
  if ((type & 0xFFF0) == kTypeString) {
    return "TEXT";
  }
  if ((type & 0xFFF0) == kTypeByte) {
    return "BIN";
  }

  const uint16_t shape = type & 0x000F;
  if (shape == 1) {
    return isComplex ? "SCLR-C" : "SCLR";
  }
  if (shape == 2 || shape == 3) {
    return isComplex ? "VECT-C" : "VECT";
  }
  return "";
}

bool isTextType(uint16_t type) {
  return (type & 0xFFF0) == kTypeString;
}

bool isCompositePath(const std::string& path) {
  return path.find('.') != std::string::npos || path.find('{') != std::string::npos;
}

bool isIdent(const std::string& s) {
  if (s.empty()) {
    return false;
  }
  const unsigned char c0 = static_cast<unsigned char>(s.front());
  if (!(std::isalpha(c0) || c0 == '_')) {
    return false;
  }
  for (size_t i = 1; i < s.size(); ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (!(std::isalnum(c) || c == '_')) {
      return false;
    }
  }
  return true;
}

std::string makeTempPathName() {
  static std::atomic<unsigned long long> counter{0};
  const unsigned long long id = counter.fetch_add(1, std::memory_order_relaxed) + 1;
  return "__auxlab2_tmp_path__" + std::to_string(id);
}

class ScopedPathBinding {
public:
  ScopedPathBinding() = default;
  ~ScopedPathBinding() { cleanup(); }

  ScopedPathBinding(const ScopedPathBinding&) = delete;
  ScopedPathBinding& operator=(const ScopedPathBinding&) = delete;

  bool bind(auxContext*& ctx, const std::string& path, const auxConfig& cfg) {
    cleanup();
    if (!ctx || path.empty()) {
      return false;
    }
    ctx_ = ctx;
    if (!isCompositePath(path)) {
      pathName_ = path;
      obj_ = aux_get_var(ctx_, pathName_);
      return obj_ != nullptr;
    }

    tmpName_ = makeTempPathName();
    std::string preview;
    if (aux_eval(&ctx, tmpName_ + "=" + path, cfg, preview) != 0) {
      ctx_ = ctx;
      tmpName_.clear();
      return false;
    }
    ctx_ = ctx;
    pathName_ = tmpName_;
    obj_ = aux_get_var(ctx_, pathName_);
    if (!obj_) {
      cleanup();
      return false;
    }
    return true;
  }

  bool bindDirect(auxContext*& ctx, AuxObj obj) {
    cleanup();
    ctx_ = ctx;
    obj_ = obj;
    return obj_ != nullptr;
  }

  AuxObj obj() const { return obj_; }
  const std::string& pathName() const { return pathName_; }

private:
  void cleanup() {
    if (ctx_ && !tmpName_.empty()) {
      aux_del_var(ctx_, tmpName_);
    }
    obj_ = nullptr;
    pathName_.clear();
    tmpName_.clear();
    ctx_ = nullptr;
  }

  auxContext* ctx_ = nullptr;
  AuxObj obj_ = nullptr;
  std::string pathName_;
  std::string tmpName_;
};

AuxObj resolveObjByPath(auxContext*& ctx, const std::string& path, const auxConfig& cfg, ScopedPathBinding& binding) {
  const auto dot = path.find('.');
  const auto brace = path.find('{');

  // Direct one-level struct-member resolution: root.member
  if (dot != std::string::npos && brace == std::string::npos) {
    const std::string root = path.substr(0, dot);
    const std::string member = path.substr(dot + 1);
    if (isIdent(root) && isIdent(member) && path.find('.', dot + 1) == std::string::npos) {
      auto members = aux_get_struct(ctx, root);
      auto it = members.find(member);
      if (it != members.end() && binding.bindDirect(ctx, it->second)) {
        return it->second;
      }
    }
  }

  // Direct one-level cell-member resolution: root{N}
  if (brace != std::string::npos && dot == std::string::npos) {
    const std::string root = path.substr(0, brace);
    if (isIdent(root) && path.back() == '}') {
      const size_t close = path.find('}', brace + 1);
      if (close == path.size() - 1) {
        const std::string idxText = path.substr(brace + 1, close - brace - 1);
        bool digits = !idxText.empty();
        for (char ch : idxText) {
          if (!std::isdigit(static_cast<unsigned char>(ch))) {
            digits = false;
            break;
          }
        }
        if (digits) {
          const size_t oneBased = static_cast<size_t>(std::stoul(idxText));
          if (oneBased > 0) {
            auto cells = aux_get_cell(ctx, root);
            const size_t idx = oneBased - 1;
            if (idx < cells.size() && binding.bindDirect(ctx, cells[idx])) {
              return cells[idx];
            }
          }
        }
      }
    }
  }

  if (!binding.bind(ctx, path, cfg)) {
    return nullptr;
  }
  return binding.obj();
}

std::string formatChannelRms(long double sumSquares, size_t length) {
  if (length == 0) return "inf";
  if (sumSquares <= 0) return "-inf";
  const double mean = static_cast<double>(sumSquares / length);
  std::ostringstream out;
  out << std::fixed << std::setprecision(1) << 10.0 * std::log10(mean) + kRmsDbOffset;
  return out.str();
}

long double sumSquares(const double* samples, size_t count, long double sum = 0) {
  for (size_t i = 0; i < count; ++i) {
    sum += static_cast<long double>(samples[i]) * samples[i];
  }
  return sum;
}

}  // namespace

std::string AuxEngineFacade::cachedRmsForObj(const AuxObj& obj) const {
  const int channels = aux_num_channels(obj);
  if (channels <= 0) {
    return {};
  }
  std::vector<size_t> lengths(static_cast<size_t>(channels));
  for (int ch = 0; ch < channels; ++ch) {
    lengths[static_cast<size_t>(ch)] = aux_flatten_channel_length(obj, ch);
  }

  auto& entry = rmsCache_[obj];
  if (entry.lengths == lengths) return entry.display;

  std::ostringstream display;
  AuxSignal prefix{};
  if (channels == 1 && aux_progressive_audio(obj) && aux_get_segment(obj, 0, 0, prefix) && prefix.nSamples == lengths.front()) {
    const size_t previous = entry.lengths.empty() ? 0 : entry.lengths.front();
    const size_t begin = previous <= lengths.front() ? previous : 0;
    entry.sumSquares = sumSquares(prefix.buf + begin, lengths.front() - begin,
                                  begin ? entry.sumSquares : 0);
    display << formatChannelRms(entry.sumSquares, lengths.front());
  } else {
    for (int ch = 0; ch < channels; ++ch) {
      long double sum = 0;
      AuxSignal seg{};
      for (int i = 0; aux_get_segment(obj, ch, i, seg); ++i) {
        sum = sumSquares(seg.buf, seg.nSamples, sum);
      }
      if (ch) display << ", ";
      display << formatChannelRms(sum, lengths[ch]);
    }
  }
  entry.lengths = std::move(lengths);
  entry.display = display.str();
  return entry.display;
}

void AuxEngineFacade::clearValueCaches() const {
  rmsCache_.clear();
  signalDataCache_.clear();
}

void AuxEngineFacade::retainWorkspaceRms(AuxObj exclude) const {
  std::set<AuxObj> workspaceAudio;
  for (const auto& name : variableNames()) {
    const auto obj = aux_get_var(activeCtx_, name);
    if (obj && obj != exclude && aux_is_audio(obj)) workspaceAudio.insert(obj);
  }
  for (auto it = rmsCache_.begin(); it != rmsCache_.end();) {
    if (workspaceAudio.count(it->first)) ++it;
    else it = rmsCache_.erase(it);
  }
  signalDataCache_.clear();
}

namespace {
bool commandMayMutateValues(const std::string& command) {
  bool inString = false;
  for (size_t i = 0; i < command.size(); ++i) {
    const char ch = command[i];
    if (ch == '"') {
      inString = !inString;
      continue;
    }
    if (inString) {
      continue;
    }
    if (ch == '/' && i + 1 < command.size() && command[i + 1] == '/') {
      while (i < command.size() && command[i] != '\n') {
        ++i;
      }
      continue;
    }
    if (ch == '<' && i + 1 < command.size() && command[i + 1] == '-') {
      return true;
    }
    if (ch != '=') {
      continue;
    }
    const char prev = i > 0 ? command[i - 1] : '\0';
    const char next = i + 1 < command.size() ? command[i + 1] : '\0';
    if (prev == '=' || prev == '<' || prev == '>' || prev == '!') {
      continue;
    }
    if (next == '=') {
      continue;
    }
    return true;
  }
  return false;
}

std::string readTmpFile(FILE* f) {
  if (!f) {
    return {};
  }
  std::fflush(f);
  std::fseek(f, 0, SEEK_SET);
  std::string out;
  char buf[4096];
  while (true) {
    const size_t n = std::fread(buf, 1, sizeof(buf), f);
    if (n == 0) {
      break;
    }
    out.append(buf, n);
  }
  return out;
}

class ScopedStdCapture {
public:
  ScopedStdCapture() {
    std::fflush(stdout);
    std::fflush(stderr);

    oldStdoutFd_ = AUX_DUP(AUX_FILENO(stdout));
    oldStderrFd_ = AUX_DUP(AUX_FILENO(stderr));
    if (oldStdoutFd_ < 0 || oldStderrFd_ < 0) {
      return;
    }

    stdoutTmp_ = std::tmpfile();
    stderrTmp_ = std::tmpfile();
    if (!stdoutTmp_ || !stderrTmp_) {
      return;
    }

    if (AUX_DUP2(AUX_FILENO(stdoutTmp_), AUX_FILENO(stdout)) < 0) {
      return;
    }
    if (AUX_DUP2(AUX_FILENO(stderrTmp_), AUX_FILENO(stderr)) < 0) {
      return;
    }

    oldCoutBuf_ = std::cout.rdbuf(coutBuffer_.rdbuf());
    oldCerrBuf_ = std::cerr.rdbuf(cerrBuffer_.rdbuf());
    active_ = true;
  }

  ~ScopedStdCapture() {
    restore();
  }

  std::string output() const {
    std::cout.flush();
    std::cerr.flush();
    std::string s = readTmpFile(stdoutTmp_);
    s += readTmpFile(stderrTmp_);
    s += coutBuffer_.str();
    s += cerrBuffer_.str();
    return s;
  }

private:
  void restore() {
    if (oldCoutBuf_) {
      std::cout.rdbuf(oldCoutBuf_);
      oldCoutBuf_ = nullptr;
    }
    if (oldCerrBuf_) {
      std::cerr.rdbuf(oldCerrBuf_);
      oldCerrBuf_ = nullptr;
    }

    std::fflush(stdout);
    std::fflush(stderr);

    if (oldStdoutFd_ >= 0) {
      AUX_DUP2(oldStdoutFd_, AUX_FILENO(stdout));
      AUX_CLOSE(oldStdoutFd_);
      oldStdoutFd_ = -1;
    }
    if (oldStderrFd_ >= 0) {
      AUX_DUP2(oldStderrFd_, AUX_FILENO(stderr));
      AUX_CLOSE(oldStderrFd_);
      oldStderrFd_ = -1;
    }

    if (stdoutTmp_) {
      std::fclose(stdoutTmp_);
      stdoutTmp_ = nullptr;
    }
    if (stderrTmp_) {
      std::fclose(stderrTmp_);
      stderrTmp_ = nullptr;
    }
    active_ = false;
  }

  bool active_ = false;
  int oldStdoutFd_ = -1;
  int oldStderrFd_ = -1;
  FILE* stdoutTmp_ = nullptr;
  FILE* stderrTmp_ = nullptr;
  std::ostringstream coutBuffer_;
  std::ostringstream cerrBuffer_;
  std::streambuf* oldCoutBuf_ = nullptr;
  std::streambuf* oldCerrBuf_ = nullptr;
};
}  // namespace

AuxEngineFacade::AuxEngineFacade() {
  cfg_.sample_rate = 22050;
  cfg_.display_precision = 6;
  cfg_.display_limit_x = 10;
  cfg_.display_limit_y = 10;
  cfg_.display_limit_bytes = 256;
  cfg_.display_limit_str = 32;
  cfg_.debug_hook = nullptr;
}

AuxEngineFacade::~AuxEngineFacade() {
  if (rootCtx_) {
    aux_close(rootCtx_);
  }
}

bool AuxEngineFacade::init() {
  clearValueCaches();
  rootCtx_ = aux_init(&cfg_);
  activeCtx_ = rootCtx_;
  return rootCtx_ != nullptr;
}

bool AuxEngineFacade::installGraphicsBackend(const auxGraphicsBackend& backend, std::string& err) {
  if (!rootCtx_) {
    err = "AUX engine is not initialized.";
    return false;
  }
  if (aux_install_graphics_backend(rootCtx_, backend) != 0) {
    err = "Failed to install graphics backend.";
    return false;
  }
  return true;
}

bool AuxEngineFacade::installPlaybackBackend(const auxPlaybackBackend& backend, auxStreamStartHook startStream, auxPlaybackCallbackStartHook callbackStart,
                                        auxPlaybackDeviceStartHook deviceStart, std::string& err) {
  if (!rootCtx_) {
    err = "AUX engine is not initialized.";
    return false;
  }
  if (aux_install_playback_backend(rootCtx_, backend, startStream, callbackStart, deviceStart) != 0) {
    err = "Failed to install playback backend.";
    return false;
  }
  return true;
}

void AuxEngineFacade::clearGraphicsBackend() {
  if (!rootCtx_) {
    return;
  }
  aux_clear_graphics_backend(rootCtx_);
}

void AuxEngineFacade::clearPlaybackBackend() {
  if (!rootCtx_) {
    return;
  }
  aux_clear_playback_backend(rootCtx_);
}

EvalResult AuxEngineFacade::eval(const std::string& command) {
  EvalResult out;
  if (!rootCtx_) {
    out.status = 1;
    out.output = "AUX engine is not initialized.";
    return out;
  }

  std::string preview;
  std::string captured;
  {
    ScopedStdCapture cap;
    out.status = aux_eval(&activeCtx_, command, cfg_, preview);
    captured = filterCapturedNoise(cap.output());
  }
  if (out.status == static_cast<int>(auxEvalStatus::AUX_EVAL_OK) && commandMayMutateValues(command)) {
    auto dest = playAssignmentDestination(command);
    if (dest.isEmpty()) {
      // A filter with only named inputs can only replace its destination.
      static const QRegularExpression namedFilter(
          R"(^\s*([A-Za-z_]\w*)\s*<-\s*[A-Za-z_]\w*\.filt\s*\(\s*[A-Za-z_]\w*(?:\s*,\s*[A-Za-z_]\w*){0,2}\s*\)\s*;?\s*$)");
      dest = namedFilter.match(QString::fromStdString(command)).captured(1);
    }
    if (dest.isEmpty()) clearValueCaches();
    else retainWorkspaceRms(aux_get_var(activeCtx_, dest.toStdString()));
  }

  out.output = captured;
  if (!preview.empty()) {
    if (!out.output.empty() && out.output.back() != '\n') {
      out.output.push_back('\n');
    }
    out.output += preview;
  }

  auxDebugInfo info{};
  const bool hasPauseInfo = activeCtx_ && aux_debug_get_pause_info(activeCtx_, info) == 0;
  if (out.status == static_cast<int>(auxEvalStatus::AUX_EVAL_PAUSED) || hasPauseInfo) {
    paused_ = true;
    if (hasPauseInfo) {
      pauseInfo_ = info;
      activeCtx_ = info.ctx ? *info.ctx : activeCtx_;
    } else {
      activeCtx_ = activeCtx_ ? activeCtx_ : rootCtx_;
    }
  } else {
    paused_ = false;
    activeCtx_ = rootCtx_;
  }
  return out;
}

std::shared_ptr<const auxProgressiveAudio> AuxEngineFacade::progressiveAudio(const std::string& path) const {
  const auto firstDot = path.find('.');
  const std::string root = path.substr(0, firstDot);
  if (!activeCtx_ || !isIdent(root)) return nullptr;
  AuxObj obj = aux_get_var(activeCtx_, root);
  size_t pos = firstDot;
  while (obj && pos != std::string::npos) {
    const size_t start = pos + 1;
    pos = path.find('.', start);
    const std::string member = path.substr(start, pos - start);
    if (!isIdent(member)) return nullptr;
    obj = aux_get_struct_member(obj, member);
  }
  return aux_progressive_audio(obj);
}

int AuxEngineFacade::pollAsync() {
  if (!activeCtx_ && !rootCtx_) {
    return 0;
  }
  bool activeFiltersOnly = true;
  bool rootFiltersOnly = true;
  int changed = activeCtx_ ? aux_poll_async(activeCtx_, activeFiltersOnly) : 0;
  if (rootCtx_ && rootCtx_ != activeCtx_) {
    changed += aux_poll_async(rootCtx_, rootFiltersOnly);
  }
  if (changed && activeFiltersOnly && rootFiltersOnly) {
    // Progress only appends samples to workspace audio. Keep its accumulated
    // RMS, but invalidate snapshots of handle members such as y.h.block.
    retainWorkspaceRms();
  } else if (changed) {
    clearValueCaches();
  }
  return changed;
}

QString AuxEngineFacade::playAssignmentDestination(const std::string& command) {
  static const QRegularExpression play(R"(^\s*([A-Za-z_]\w*)\s*=\s*play\s*\(\s*[A-Za-z_]\w*\s*\)\s*;?\s*$)");
  return play.match(QString::fromStdString(command)).captured(1);
}

std::vector<std::string> AuxEngineFacade::variableNames() const {
  return aux_enum_vars(activeCtx_);
}

SignalDataPtr AuxEngineFacade::getAudioLayout(const std::string& name) const {
  auto obj = aux_get_var(activeCtx_, name);
  if (!obj || !aux_is_audio(obj)) return {};
  auto data = std::make_shared<SignalData>();
  data->isAudio = true;
  data->channels.resize(aux_num_channels(obj));
  double origin = std::numeric_limits<double>::infinity();
  AuxSignal seg{};
  for (int ch = 0; ch < static_cast<int>(data->channels.size()); ++ch) {
    for (int i = 0; aux_get_segment(obj, ch, i, seg); ++i) {
      origin = std::min(origin, seg.tmark);
      if (seg.fs > 0) data->sampleRate = seg.fs;
    }
  }
  if (!std::isfinite(origin) || data->sampleRate <= 0) return {};
  data->startTimeSec = origin / 1000.0;
  for (int ch = 0; ch < static_cast<int>(data->channels.size()); ++ch) {
    auto& segments = data->channels[ch].segments;
    for (int i = 0; aux_get_segment(obj, ch, i, seg); ++i) {
      if (!seg.nSamples) continue;
      const int start = static_cast<int>(std::llround((seg.tmark - origin) * data->sampleRate / 1000.0));
      segments.push_back({start, static_cast<int>(seg.nSamples)});
    }
    std::sort(segments.begin(), segments.end(), [](const auto& left, const auto& right) {
      return left.startSample < right.startSample;
    });
  }
  return data;
}

std::vector<VarSnapshot> AuxEngineFacade::listVariables() const {
  std::vector<VarSnapshot> vars;
  auxContext* ctx = paused_ ? activeCtx_ : rootCtx_;
  if (!ctx) {
    ctx = activeCtx_;
  }
  if (!ctx) {
    return vars;
  }

  auto names = aux_enum_vars(ctx);
  vars.reserve(names.size());
  for (const auto& name : names) {
    if (name.rfind("__auxlab2_undo_", 0) == 0) continue;
    auto obj = aux_get_var(ctx, name);
    if (!obj) {
      continue;
    }

    VarSnapshot snap;
    snap.name = name;
    snap.isAudio = aux_is_audio(obj);
    snap.channels = aux_num_channels(obj);
    snap.type = aux_type(obj);
    snap.typeTag = shortTypeTag(snap.type);
    aux_describe_var(ctx, obj, cfg_, snap.type, snap.size, snap.preview);
    if (snap.typeTag == "SCLR" || (snap.typeTag == "HNDL" && isScalarShape(snap.type))) {
      snap.preview = scalarOnlyPreview(snap.preview);
    } else if (snap.typeTag == "STRC") {
      snap.preview = structFaceOnlyPreview(snap.preview);
    }
    if (snap.isAudio) {
      snap.rms = cachedRmsForObj(obj);
    }
    vars.push_back(std::move(snap));
  }
  return vars;
}

std::vector<VarSnapshot> AuxEngineFacade::listStructMembers(const std::string& path) const {
  std::vector<VarSnapshot> out;
  auxContext* ctx = paused_ ? activeCtx_ : rootCtx_;
  if (!ctx) {
    ctx = activeCtx_;
  }
  if (!ctx || path.empty()) {
    return out;
  }

  ScopedPathBinding binding;
  if (!binding.bind(ctx, path, cfg_)) {
    return out;
  }

  std::map<std::string, AuxObj> members = aux_get_struct(ctx, binding.pathName());
  out.reserve(members.size());
  for (const auto& kv : members) {
    if (!kv.second) {
      continue;
    }
    VarSnapshot snap;
    snap.name = kv.first;
    snap.type = aux_type(kv.second);
    snap.typeTag = shortTypeTag(snap.type);
    snap.isAudio = aux_is_audio(kv.second);
    snap.channels = aux_num_channels(kv.second);
    aux_describe_var(ctx, kv.second, cfg_, snap.type, snap.size, snap.preview);
    if (snap.typeTag == "SCLR" || (snap.typeTag == "HNDL" && isScalarShape(snap.type))) {
      snap.preview = scalarOnlyPreview(snap.preview);
    } else if (snap.typeTag == "STRC") {
      snap.preview = structFaceOnlyPreview(snap.preview);
    }
    if (snap.isAudio) {
      snap.rms = cachedRmsForObj(kv.second);
    }
    out.push_back(std::move(snap));
  }
  return out;
}

std::vector<VarSnapshot> AuxEngineFacade::listCellMembers(const std::string& path) const {
  std::vector<VarSnapshot> out;
  auxContext* ctx = paused_ ? activeCtx_ : rootCtx_;
  if (!ctx) {
    ctx = activeCtx_;
  }
  if (!ctx || path.empty()) {
    return out;
  }

  ScopedPathBinding binding;
  if (!binding.bind(ctx, path, cfg_)) {
    return out;
  }

  std::vector<AuxObj> cells = aux_get_cell(ctx, binding.pathName());
  out.reserve(cells.size());
  for (size_t i = 0; i < cells.size(); ++i) {
    const AuxObj& obj = cells[i];
    if (!obj) {
      continue;
    }
    VarSnapshot snap;
    snap.name = std::to_string(i + 1);
    snap.type = aux_type(obj);
    snap.typeTag = shortTypeTag(snap.type);
    snap.isAudio = aux_is_audio(obj);
    snap.channels = aux_num_channels(obj);
    aux_describe_var(ctx, obj, cfg_, snap.type, snap.size, snap.preview);
    if (snap.typeTag == "SCLR" || (snap.typeTag == "HNDL" && isScalarShape(snap.type))) {
      snap.preview = scalarOnlyPreview(snap.preview);
    } else if (snap.typeTag == "STRC") {
      snap.preview = structFaceOnlyPreview(snap.preview);
    }
    if (snap.isAudio) {
      snap.rms = cachedRmsForObj(obj);
    }
    out.push_back(std::move(snap));
  }
  return out;
}

SignalDataPtr AuxEngineFacade::getSignalData(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return nullptr;
  }

  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return nullptr;
  }

  const int channels = aux_num_channels(obj);
  std::vector<size_t> lengths;
  lengths.reserve(static_cast<size_t>(std::max(channels, 0)) * 3 + 1);
  lengths.push_back(static_cast<size_t>(aux_type(obj)));
  for (int ch = 0; ch < channels; ++ch) {
    lengths.push_back(aux_flatten_channel_length(obj, ch));
    const int segCount = aux_num_segments(obj, ch);
    lengths.push_back(static_cast<size_t>(std::max(segCount, 0)));
    if (segCount > 0) {
      AuxSignal seg{};
      if (aux_get_segment(obj, ch, 0, seg)) {
        lengths.push_back(static_cast<size_t>(seg.nGroups));
      }
    }
  }

  // Members of live handles can change in place without changing shape.
  if (obj != aux_get_var(ctx, varName)) return buildSignalDataFromAuxObj(obj, aux_get_fs(ctx));
  auto it = signalDataCache_.find(obj);
  if (it != signalDataCache_.end() && it->second.first == lengths) {
    return it->second.second;
  }

  auto data = buildSignalDataFromAuxObj(obj, aux_get_fs(ctx));
  signalDataCache_[obj] = {std::move(lengths), data};
  return data;
}

bool AuxEngineFacade::hasSignalData(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return false;
  }

  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return false;
  }
  return aux_num_channels(obj) > 0;
}

std::optional<QVector<double>> AuxEngineFacade::getNumericVector(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return std::nullopt;
  }

  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return std::nullopt;
  }

  if (aux_num_channels(obj) != 1) {
    return std::nullopt;
  }

  const size_t len = aux_flatten_channel_length(obj, 0);
  if (len == 0) {
    return std::nullopt;
  }

  QVector<double> values(static_cast<qsizetype>(len));
  if (aux_flatten_channel(obj, 0, values.data(), len) != len) {
    return std::nullopt;
  }
  return values;
}

std::optional<double> AuxEngineFacade::getScalarValue(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return std::nullopt;
  }

  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return std::nullopt;
  }

  if (aux_num_channels(obj) != 1) {
    return std::nullopt;
  }
  const size_t len = aux_flatten_channel_length(obj, 0);
  if (len != 1) {
    return std::nullopt;
  }

  double value = 0.0;
  if (aux_flatten_channel(obj, 0, &value, 1) != 1) {
    return std::nullopt;
  }
  return value;
}

std::vector<std::vector<double>> AuxEngineFacade::getSignalFftPowerDb(const std::string& varName,
                                                                      int viewStart,
                                                                      int viewLen,
                                                                      std::optional<double> unclampedFloorDb) const {
  std::vector<std::vector<double>> out;
  if (!activeCtx_) {
    return out;
  }

  auxContext* ctx = activeCtx_;
  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return out;
  }

  const int channels = aux_num_channels(obj);
  if (channels <= 0) {
    return out;
  }

  int sampleRate = aux_get_fs(ctx);
  if (sampleRate <= 0) sampleRate = 1;
  int offsetSamples = 0;
  const auto sig = getSignalData(varName);
  if (sig && sig->isAudio && sig->sampleRate > 0) {
    sampleRate = sig->sampleRate;
    offsetSamples = std::max(0, static_cast<int>(std::llround(sig->startTimeSec * sampleRate)));
  }
  const int start = std::max(0, viewStart);
  const int len = std::max(1, viewLen);

  out.resize(static_cast<size_t>(channels));
  for (int ch = 0; ch < channels; ++ch) {
    std::vector<double> db;
    const bool ok = unclampedFloorDb.has_value()
                        ? aux_fft_power_db(obj, ch, start, len, offsetSamples, db, *unclampedFloorDb)
                        : aux_fft_power_db(obj, ch, start, len, offsetSamples, db);
    if (ok) {
      out[static_cast<size_t>(ch)] = std::move(db);
    }
  }
  return out;
}

std::optional<uint16_t> AuxEngineFacade::getValueType(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return std::nullopt;
  }

  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return std::nullopt;
  }
  return aux_type(obj);
}

bool AuxEngineFacade::isAudioVar(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return false;
  }
  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return false;
  }
  return aux_is_audio(obj);
}

bool AuxEngineFacade::isStringVar(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return false;
  }
  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return false;
  }
  return isTextType(aux_type(obj));
}

bool AuxEngineFacade::isStructVar(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx || varName.empty()) {
    return false;
  }
  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return false;
  }
  const uint16_t type = aux_type(obj);
  return (type & (kTypeStrut | kTypeHandle)) != 0;
}

bool AuxEngineFacade::isCellVar(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx || varName.empty()) {
    return false;
  }
  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return false;
  }
  return (aux_type(obj) & kTypeCell) != 0;
}

bool AuxEngineFacade::isBinaryVar(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return false;
  }
  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return false;
  }
  return (aux_type(obj) & 0xFFF0) == kTypeByte;
}

std::optional<std::string> AuxEngineFacade::getStringValue(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return std::nullopt;
  }
  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return std::nullopt;
  }

  uint16_t type = aux_type(obj);
  if (!isTextType(type)) {
    return std::nullopt;
  }

  auxConfig cfg = cfg_;
  cfg.display_limit_str = 1024 * 1024;
  cfg.display_limit_bytes = 1024 * 1024;

  std::string size;
  std::string preview;
  aux_describe_var(ctx, obj, cfg, type, size, preview);
  return preview;
}

std::optional<BinaryData> AuxEngineFacade::getBinaryData(const std::string& varName) const {
  auxContext* ctx = activeCtx_;
  if (!ctx) {
    return std::nullopt;
  }
  ScopedPathBinding binding;
  auto obj = resolveObjByPath(ctx, varName, cfg_, binding);
  if (!obj) {
    return std::nullopt;
  }

  if ((aux_type(obj) & 0xFFF0) != kTypeByte) {
    return std::nullopt;
  }

  BinaryData out;
  const int channels = aux_num_channels(obj);
  for (int ch = 0; ch < channels; ++ch) {
    const int segments = aux_num_segments(obj, ch);
    for (int segIndex = 0; segIndex < segments; ++segIndex) {
      AuxSignal seg{};
      if (!aux_get_segment(obj, ch, segIndex, seg)) {
        continue;
      }
      if (seg.bufType != 'B' || !seg.buf || seg.nSamples == 0) {
        continue;
      }
      const auto* ptr = reinterpret_cast<const unsigned char*>(seg.buf);
      out.bytes.insert(out.bytes.end(), ptr, ptr + seg.nSamples);
    }
  }

  if (out.bytes.empty()) {
    return std::nullopt;
  }
  return out;
}

bool AuxEngineFacade::loadUdfFile(const std::string& fullPath, std::string& err) {
  if (!activeCtx_) {
    err = "AUX context is not initialized.";
    return false;
  }

  std::filesystem::path p(fullPath);
  if (!std::filesystem::exists(p)) {
    err = "UDF file not found.";
    return false;
  }

  const std::string udfName = p.stem().string();
  const std::string udfDir = p.parent_path().string();

  const int defRes = aux_define_udf(activeCtx_, udfName, udfDir, err);
  if (defRes != 0) {
    if (err.empty()) {
      err = "Failed to define UDF.";
    }
    return false;
  }

  const int regRes = aux_register_udf(activeCtx_, udfName);
  if (regRes != 0) {
    err = "Failed to register UDF.";
    return false;
  }
  return true;
}

bool AuxEngineFacade::reloadUdfByName(const std::string& udfName, std::string& err) {
  if (udfName.empty()) {
    err = "UDF name is empty.";
    return false;
  }

  std::vector<std::filesystem::path> searchRoots;
  const RuntimeSettingsSnapshot settings = runtimeSettings();
  searchRoots.reserve(settings.udfPaths.size() + 1);
  for (const std::string& rawPath : settings.udfPaths) {
    if (!rawPath.empty()) {
      searchRoots.emplace_back(rawPath);
    }
  }
  searchRoots.emplace_back(std::filesystem::current_path());

  const std::filesystem::path fileName = udfName + ".aux";
  for (const auto& root : searchRoots) {
    std::error_code ec;
    const std::filesystem::path candidate = root / fileName;
    if (!std::filesystem::exists(candidate, ec) || ec) {
      continue;
    }
    std::string loadErr;
    if (loadUdfFile(candidate.string(), loadErr)) {
      return true;
    }
    err = loadErr;
    return false;
  }

  err = "UDF file not found: " + fileName.string();
  return false;
}

std::vector<std::string> AuxEngineFacade::forgetUdfsAfterDirectoryChange(
    const std::string& oldDir, const std::string& newDir, const std::vector<std::string>& pinnedFiles) {
  std::vector<std::string> forgotten;
  if (!activeCtx_) {
    return forgotten;
  }

  // auxe records UDF paths lower-cased, so compare canonical lower-case strings (canonical so
  // that symlinked spellings such as /tmp and /private/tmp on macOS still match).
  auto normalized = [](const std::filesystem::path& p) {
    std::error_code ec;
    std::filesystem::path canonical = std::filesystem::weakly_canonical(p, ec);
    if (ec) {
      canonical = p.lexically_normal();
    }
    std::string s = canonical.string();
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    while (s.size() > 1 && (s.back() == '/' || s.back() == '\\')) {
      s.pop_back();
    }
    return s;
  };

  const std::filesystem::path oldBase(oldDir);
  const std::string oldDirKey = normalized(oldBase);
  std::set<std::string> pinned;
  for (const std::string& file : pinnedFiles) {
    pinned.insert(normalized(std::filesystem::path(file)));
  }

  for (const auto& [name, fullName] : aux_list_udfs(activeCtx_)) {
    if (fullName.empty()) {
      continue;
    }
    std::filesystem::path resolved(fullName);
    const bool relative = !resolved.is_absolute();
    if (relative) {
      resolved = oldBase / resolved;
    }
    if (pinned.count(normalized(resolved)) != 0) {
      continue;
    }
    std::error_code ec;
    const bool shadowed = std::filesystem::exists(std::filesystem::path(newDir) / (name + ".aux"), ec) && !ec;
    if (relative || normalized(resolved.parent_path()) == oldDirKey || shadowed) {
      if (aux_forget_udf(activeCtx_, name) == 0) {
        forgotten.push_back(name);
      }
    }
  }
  return forgotten;
}

bool AuxEngineFacade::setBreakpoint(const std::string& udfName, int line, bool enabled, std::string& err) {
  if (!activeCtx_) {
    err = "AUX context is not initialized.";
    return false;
  }
  if (udfName.empty() || line <= 0) {
    err = "Invalid UDF name or line number.";
    return false;
  }

  const int regRes = aux_register_udf(activeCtx_, udfName);
  if (regRes != 0) {
    err = "UDF is not registered.";
    return false;
  }

  int rc = 0;
  if (enabled) {
    rc = aux_debug_add_breakpoints(activeCtx_, udfName, std::vector<int>{line});
  } else {
    rc = aux_debug_del_breakpoints(activeCtx_, udfName, std::vector<int>{-line});
  }
  if (rc != 0) {
    err = enabled ? "Failed to add breakpoint." : "Failed to remove breakpoint.";
    return false;
  }
  return true;
}

std::set<int> AuxEngineFacade::getBreakpoints(const std::string& udfName) const {
  std::set<int> out;
  if (!activeCtx_ || udfName.empty()) {
    return out;
  }

  std::vector<int> lines;
  auto current = aux_debug_view_breakpoints(activeCtx_, udfName, lines);
  for (int v : current) {
    if (v > 0) {
      out.insert(v);
    }
  }
  return out;
}

bool AuxEngineFacade::deleteVar(const std::string& varName) {
  if (!activeCtx_) {
    return false;
  }
  if (aux_del_var(activeCtx_, varName) != 0) {
    return false;
  }
  clearValueCaches();
  return true;
}

bool AuxEngineFacade::copyVar(const std::string& fromName, const std::string& toName) {
  if (!activeCtx_ || fromName.empty() || toName.empty()) {
    return false;
  }
  std::string preview;
  const std::string expr = toName + "=" + fromName + ";";
  if (aux_eval(&activeCtx_, expr, cfg_, preview) != static_cast<int>(auxEvalStatus::AUX_EVAL_OK)) {
    return false;
  }
  retainWorkspaceRms(aux_get_var(activeCtx_, toName));
  return true;
}

bool AuxEngineFacade::setHandleValues(const std::string& varName, const std::vector<std::uint64_t>& ids) {
  if (!activeCtx_ || varName.empty()) {
    return false;
  }
  if (aux_set_handle_values(activeCtx_, varName, ids) != 0) {
    return false;
  }
  clearValueCaches();
  return true;
}

bool AuxEngineFacade::updateRuntimeHandleMembers(std::uint64_t handleId, const std::map<std::string, double>& members) {
  if (!activeCtx_ || handleId == 0 || members.empty()) {
    return false;
  }
  bool updated = false;
  if (aux_update_runtime_handle_members(activeCtx_, handleId, members) == 0) {
    updated = true;
  }
  if (rootCtx_ && rootCtx_ != activeCtx_ && aux_update_runtime_handle_members(rootCtx_, handleId, members) == 0) {
    updated = true;
  }
  // Scalar status updates do not change the backing audio samples.
  return updated;
}

bool AuxEngineFacade::invokePlaybackCallback(std::uint64_t id, const auxPlaybackCallbackSpec& spec,
      const auxPlaybackCallbackPayload& payload, std::map<uint64_t, AuxObj>& graphics, std::string& output) {
  ScopedStdCapture capture;
  std::string error;
  const int status = aux_invoke_playback_callback(rootCtx_, id, spec, payload, graphics, error);
  output = filterCapturedNoise(capture.output()) + error;
  clearValueCaches();
  return status == 0;
}

bool AuxEngineFacade::invokeRecordCallback(std::uint64_t sessionId,
                                           const std::string& callbackName,
                                           const auxRecordCallbackPayload& payload,
                                           std::string& output) {
  auxContext* ctx = activeCtx_ ? activeCtx_ : rootCtx_;
  if (!ctx) {
    output = "AUX engine is not initialized.";
    return false;
  }

  std::string preview;
  std::string captured;
  int status = 1;
  {
    ScopedStdCapture cap;
    status = aux_invoke_record_callback(&ctx, sessionId, callbackName, payload, cfg_, preview);
    captured = filterCapturedNoise(cap.output());
  }

  output = captured;
  if (!preview.empty()) {
    if (!output.empty() && output.back() != '\n') {
      output.push_back('\n');
    }
    output += preview;
  }

  activeCtx_ = ctx ? ctx : rootCtx_;
  paused_ = false;
  const bool ok = status == static_cast<int>(auxEvalStatus::AUX_EVAL_OK);
  if (ok) {
    clearValueCaches();
  }
  return ok;
}

bool AuxEngineFacade::attachRecordCallbackOutputsToHandle(std::uint64_t sessionId,
                                                          std::uint64_t handleId) {
  bool updated = false;
  if (activeCtx_ && aux_attach_record_callback_outputs_to_handle(activeCtx_, sessionId, handleId) == 0) {
    updated = true;
  }
  if (rootCtx_ && rootCtx_ != activeCtx_ &&
      aux_attach_record_callback_outputs_to_handle(rootCtx_, sessionId, handleId) == 0) {
    updated = true;
  }
  if (updated) clearValueCaches();
  return updated;
}

std::string AuxEngineFacade::engineVersion() const {
  auxContext* ctx = activeCtx_ ? activeCtx_ : rootCtx_;
  if (!ctx) {
    return {};
  }
  return aux_version(ctx);
}

bool AuxEngineFacade::isPaused() const {
  return paused_;
}

auxContext* AuxEngineFacade::activeContext() const {
  return activeCtx_;
}

auxContext* AuxEngineFacade::rootContext() const {
  return rootCtx_;
}

std::optional<auxDebugInfo> AuxEngineFacade::pauseInfo() const {
  if (!paused_ || !activeCtx_) {
    return std::nullopt;
  }
  auxDebugInfo info{};
  if (aux_debug_get_pause_info(activeCtx_, info) == 0) {
    return info;
  }
  return pauseInfo_;
}

RuntimeSettingsSnapshot AuxEngineFacade::runtimeSettings() const {
  RuntimeSettingsSnapshot out;
  out.sampleRate = cfg_.sample_rate;
  out.displayPrecision = cfg_.display_precision;
  out.displayLimitX = cfg_.display_limit_x;
  out.displayLimitY = cfg_.display_limit_y;
  out.displayLimitBytes = cfg_.display_limit_bytes;
  out.displayLimitStr = cfg_.display_limit_str;

  const auxContext* ctx = activeCtx_ ? activeCtx_ : rootCtx_;
  if (ctx) {
    const std::string allPaths = aux_get_udfpath(const_cast<auxContext*>(ctx));
    std::string current;
    std::istringstream lines(allPaths);
    while (std::getline(lines, current)) {
      if (!current.empty()) {
        out.udfPaths.push_back(current);
      }
    }
  }

  return out;
}

bool AuxEngineFacade::applyRuntimeSettings(const RuntimeSettingsSnapshot& settings, std::string& err) {
  if (settings.sampleRate <= 0) {
    err = "Sampling rate must be a positive integer.";
    return false;
  }
  if (settings.displayPrecision < 0 || settings.displayLimitX < 0 || settings.displayLimitY < 0 ||
      settings.displayLimitBytes < 0 || settings.displayLimitStr < 0) {
    err = "Display settings must be non-negative integers.";
    return false;
  }

  cfg_.sample_rate = settings.sampleRate;
  cfg_.display_precision = settings.displayPrecision;
  cfg_.display_limit_x = settings.displayLimitX;
  cfg_.display_limit_y = settings.displayLimitY;
  cfg_.display_limit_bytes = settings.displayLimitBytes;
  cfg_.display_limit_str = settings.displayLimitStr;
  cfg_.search_paths = settings.udfPaths;

  auxContext* ctx = activeCtx_ ? activeCtx_ : rootCtx_;
  if (!ctx && !rootCtx_) {
    return true;
  }

  if (ctx && aux_set_fs(ctx, settings.sampleRate) != 0) {
    err = "Failed to update engine sampling rate.";
    return false;
  }
  if (rootCtx_ && rootCtx_ != ctx && aux_set_fs(rootCtx_, settings.sampleRate) != 0) {
    err = "Failed to update engine sampling rate.";
    return false;
  }

  const RuntimeSettingsSnapshot cur = runtimeSettings();
  for (const std::string& p : cur.udfPaths) {
    aux_remove_udfpath(ctx, p);
  }
  for (const std::string& p : settings.udfPaths) {
    if (!p.empty()) {
      aux_add_udfpath(ctx, p);
    }
  }

  clearValueCaches();
  return true;
}

bool AuxEngineFacade::hasDebugPauseInfo(auxDebugInfo& out) const {
  if (!paused_ || !activeCtx_) {
    return false;
  }
  if (aux_debug_get_pause_info(activeCtx_, out) != 0) {
    return false;
  }
  return true;
}

auxDebugAction AuxEngineFacade::debugResume(auxDebugAction action, std::string* output) {
  if (!rootCtx_) {
    if (output) {
      *output = "AUX engine is not initialized.";
    }
    return auxDebugAction::AUX_DEBUG_NO_DEBUG;
  }

  const auto r = aux_debug_resume(&activeCtx_, action);
  if (output) {
    const char* statusMsg = aux_get_status_message(activeCtx_);
    *output = statusMsg ? statusMsg : "";
  }

  auxDebugInfo info{};
  if (aux_debug_get_pause_info(activeCtx_, info) == 0) {
    paused_ = true;
    pauseInfo_ = info;
    activeCtx_ = info.ctx ? *info.ctx : activeCtx_;
  } else {
    paused_ = false;
    activeCtx_ = rootCtx_;
  }
  clearValueCaches();
  return r;
}
