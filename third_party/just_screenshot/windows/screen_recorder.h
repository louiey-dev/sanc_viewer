#ifndef FLUTTER_PLUGIN_SCREENSHOT_SCREEN_RECORDER_H_
#define FLUTTER_PLUGIN_SCREENSHOT_SCREEN_RECORDER_H_

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace screenshot {

enum class RecordingFormat {
  kMp4,
  kGif,
};

struct RecordingConfig {
  RecordingFormat format = RecordingFormat::kMp4;
  RECT captureRect = {};
  HWND targetWindow = nullptr;  // Non-null in window recording mode
  int fps = 30;
  bool includeAudio = true;     // Applies to MP4 only
  bool includeCursor = true;
  std::wstring outputPath;
};

struct RecordingResult {
  bool success = false;
  std::string errorMessage;
  std::wstring outputPath;
  int width = 0;
  int height = 0;
  int64_t durationMs = 0;
  int frameCount = 0;
  RecordingFormat format = RecordingFormat::kMp4;
};

class ScreenRecorder {
 public:
  using FinishedCallback = std::function<void(const RecordingResult&)>;

  ScreenRecorder() = default;
  ~ScreenRecorder();

  ScreenRecorder(const ScreenRecorder&) = delete;
  ScreenRecorder& operator=(const ScreenRecorder&) = delete;

  // Starts recording asynchronously. Returns false if already recording or
  // initialization fails (outError receives details).
  bool Start(const RecordingConfig& config, FinishedCallback onFinished,
             std::string* outError);

  // Stops an active recording and blocks until the output file is finalized.
  RecordingResult Stop();

  bool IsRecording() const { return isRecording_.load(); }

 private:
  void RunRecording();
  void RunUiOverlay();
  void CloseUiOverlay();

  static LRESULT CALLBACK StopBarWndProc(HWND hwnd, UINT msg, WPARAM wParam,
                                         LPARAM lParam);
  static LRESULT CALLBACK BorderWndProc(HWND hwnd, UINT msg, WPARAM wParam,
                                        LPARAM lParam);

  RecordingConfig config_;
  FinishedCallback onFinished_;

  std::atomic<bool> isRecording_{false};
  std::atomic<bool> stopRequested_{false};
  std::atomic<bool> stopTriggeredByUi_{false};

  std::thread recordThread_;
  std::thread uiThread_;

  std::mutex uiMutex_;
  HWND stopBarHwnd_ = nullptr;
  HWND borderHwnd_ = nullptr;
  DWORD uiThreadId_ = 0;

  std::mutex resultMutex_;
  RecordingResult lastResult_;
  bool resultReady_ = false;

  int64_t startQpc_ = 0;
  int64_t qpcFreq_ = 1;
};

}  // namespace screenshot

#endif  // FLUTTER_PLUGIN_SCREENSHOT_SCREEN_RECORDER_H_
