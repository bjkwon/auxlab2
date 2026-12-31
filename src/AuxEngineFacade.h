#pragma once

#include <auxe/auxe.h>
#include <QVector>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

struct VarSnapshot {
  std::string name;
  uint16_t type = 0;
  std::string typeTag;
  std::string size;
  std::string rms;
  std::string preview;
  bool isAudio = false;
  int channels = 0;
};

struct EvalResult {
  int status = 1;
  std::string output;
};

struct SignalSegment {
  int startSample = 0;
  int length = 0;
};

struct ChannelData {
  std::vector<double> samples;
  std::vector<double> imagSamples;
  std::vector<SignalSegment> segments;
};

struct SignalData {
  bool isAudio = false;
  bool isComplex = false;
  int sampleRate = 0;
  double startTimeSec = 0.0;
  size_t matrixRows = 0;
  size_t matrixCols = 0;
  std::vector<ChannelData> channels;
  // RMS in dB over the whole channel, computed once when the signal is loaded
  // so full-timeline RMS display doesn't need to re-scan the samples. One
  // entry per channel; +inf for an empty channel, -inf for pure silence.
  std::vector<double> fullRmsDb;
};

// Shared, immutable handle to a SignalData snapshot. Sharing this pointer
// through the display pipeline (rather than passing SignalData by value)
// avoids repeatedly deep-copying the sample buffers of large signals.
using SignalDataPtr = std::shared_ptr<const SignalData>;

struct BinaryData {
  std::vector<unsigned char> bytes;
};

struct RuntimeSettingsSnapshot {
  int sampleRate = 0;
  int displayPrecision = 0;
  int displayLimitX = 0;
  int displayLimitY = 0;
  int displayLimitBytes = 0;
  int displayLimitStr = 0;
  std::vector<std::string> udfPaths;
};

SignalDataPtr buildSignalDataFromAuxObj(AuxObj obj, int defaultSampleRate);

class AuxEngineFacade {
public:
  AuxEngineFacade();
  ~AuxEngineFacade();

  bool init();
  bool installGraphicsBackend(const auxGraphicsBackend& backend, std::string& err);
  bool installPlaybackBackend(const auxPlaybackBackend& backend, auxStreamStartHook startStream, auxPlaybackCallbackStartHook callbackStart,
                                        auxPlaybackDeviceStartHook deviceStart, std::string& err);
  void clearGraphicsBackend();
  void clearPlaybackBackend();
  EvalResult eval(const std::string& command);
  int pollAsync();
  std::shared_ptr<const auxProgressiveAudio> progressiveAudio(const std::string& path) const;

  static QString playAssignmentDestination(const std::string& command);
  std::vector<std::string> variableNames() const;
  SignalDataPtr getAudioLayout(const std::string& name) const;
  std::vector<VarSnapshot> listVariables() const;
  std::vector<VarSnapshot> listStructMembers(const std::string& path) const;
  std::vector<VarSnapshot> listCellMembers(const std::string& path) const;
  SignalDataPtr getSignalData(const std::string& varName) const;
  bool hasSignalData(const std::string& varName) const;
  std::optional<QVector<double>> getNumericVector(const std::string& varName) const;
  std::optional<double> getScalarValue(const std::string& varName) const;
  std::vector<std::vector<double>> getSignalFftPowerDb(const std::string& varName, int viewStart, int viewLen,
                                                       std::optional<double> unclampedFloorDb = std::nullopt) const;
  std::optional<BinaryData> getBinaryData(const std::string& varName) const;
  std::optional<uint16_t> getValueType(const std::string& varName) const;
  bool isAudioVar(const std::string& varName) const;
  bool isBinaryVar(const std::string& varName) const;
  bool isStringVar(const std::string& varName) const;
  bool isStructVar(const std::string& varName) const;
  bool isCellVar(const std::string& varName) const;
  std::optional<std::string> getStringValue(const std::string& varName) const;
  bool loadUdfFile(const std::string& fullPath, std::string& err);
  bool reloadUdfByName(const std::string& udfName, std::string& err);
  // After the working directory changes from oldDir to newDir, drop cached UDFs whose lookup
  // depended on it (found in oldDir or via a relative path, or now shadowed by a same-named file
  // in newDir) so their next call searches again. Files in pinnedFiles (open in the editor) are
  // kept. Returns the names that were dropped.
  std::vector<std::string> forgetUdfsAfterDirectoryChange(const std::string& oldDir,
                                                          const std::string& newDir,
                                                          const std::vector<std::string>& pinnedFiles);
  bool setBreakpoint(const std::string& udfName, int line, bool enabled, std::string& err);
  std::set<int> getBreakpoints(const std::string& udfName) const;

  bool deleteVar(const std::string& varName);
  bool copyVar(const std::string& fromName, const std::string& toName);
  bool setHandleValues(const std::string& varName, const std::vector<std::uint64_t>& ids);
  bool updateRuntimeHandleMembers(std::uint64_t handleId, const std::map<std::string, double>& members);
  bool invokePlaybackCallback(std::uint64_t id, const auxPlaybackCallbackSpec& spec,
      const auxPlaybackCallbackPayload& payload, std::map<uint64_t, AuxObj>& graphics, std::string& output);
  bool invokeRecordCallback(std::uint64_t sessionId, const std::string& callbackName, const auxRecordCallbackPayload& payload, std::string& output);
  bool attachRecordCallbackOutputsToHandle(std::uint64_t sessionId, std::uint64_t handleId);
  std::string engineVersion() const;

  bool isPaused() const;
  auxContext* activeContext() const;
  auxContext* rootContext() const;
  std::optional<auxDebugInfo> pauseInfo() const;
  RuntimeSettingsSnapshot runtimeSettings() const;
  bool applyRuntimeSettings(const RuntimeSettingsSnapshot& settings, std::string& err);

  bool hasDebugPauseInfo(auxDebugInfo& out) const;
  auxDebugAction debugResume(auxDebugAction action, std::string* output = nullptr);

private:
  void clearValueCaches() const;
  void retainWorkspaceRms(AuxObj exclude = nullptr) const;
  std::string cachedRmsForObj(const AuxObj& obj) const;

  auxConfig cfg_{};
  auxContext* rootCtx_ = nullptr;
  mutable auxContext* activeCtx_ = nullptr;
  bool paused_ = false;
  auxDebugInfo pauseInfo_{};
  // Per-channel flattened-sample counts + formatted RMS, keyed by object
  // identity, so refreshVariables() doesn't rescan every audio object's
  // samples on every call. A per-channel length mismatch (reassignment,
  // in-place edit that changes length) forces recomputation for that
  // object; entries for since-deleted objects just go unused.
  struct RmsCacheEntry {
    std::vector<size_t> lengths;
    std::string display;
    long double sumSquares = 0;  // Published prefix for a progressive mono source.
  };
  mutable std::map<AuxObj, RmsCacheEntry> rmsCache_;
  // Same idea as rmsCache_, but for the built SignalData snapshot itself.
  // The key includes flattened lengths and first-segment shape metadata so
  // same-length matrix reshapes still refresh the table/plot snapshot.
  mutable std::map<AuxObj, std::pair<std::vector<size_t>, SignalDataPtr>> signalDataCache_;
};
