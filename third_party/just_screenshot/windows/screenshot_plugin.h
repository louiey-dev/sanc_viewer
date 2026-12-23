#ifndef FLUTTER_PLUGIN_SCREENSHOT_PLUGIN_H_
#define FLUTTER_PLUGIN_SCREENSHOT_PLUGIN_H_

#include <flutter/method_channel.h>
#include <flutter/plugin_registrar_windows.h>
#include <windows.h>

#include <memory>
#include <mutex>
#include <optional>

#include "screen_recorder.h"

namespace screenshot {

// Windows implementation of the screenshot & screen recording plugin.
class ScreenshotPlugin : public flutter::Plugin {
 public:
  static void RegisterWithRegistrar(flutter::PluginRegistrarWindows *registrar);

  explicit ScreenshotPlugin(
      std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> channel =
          nullptr);

  virtual ~ScreenshotPlugin();

  // Disallow copy and assign.
  ScreenshotPlugin(const ScreenshotPlugin&) = delete;
  ScreenshotPlugin& operator=(const ScreenshotPlugin&) = delete;

  // Supported methods:
  // - "capture": Capture all monitors, a region, or a visible window
  // - "startRecording": Start MP4 (with optional system audio) or GIF recording
  // - "stopRecording": Stop an active recording and finalize output
  void HandleMethodCall(
      const flutter::MethodCall<flutter::EncodableValue> &method_call,
      std::unique_ptr<flutter::MethodResult<flutter::EncodableValue>> result);

 private:
  void EnsureMessageWindow();
  void NotifyRecordingFinished(const RecordingResult& result);
  static LRESULT CALLBACK MessageWndProc(HWND hwnd, UINT msg, WPARAM wParam,
                                         LPARAM lParam);

  std::unique_ptr<flutter::MethodChannel<flutter::EncodableValue>> channel_;
  ScreenRecorder recorder_;
  HWND message_hwnd_ = nullptr;
  std::mutex finished_mutex_;
  std::optional<RecordingResult> finished_result_;
};

}  // namespace screenshot

#endif  // FLUTTER_PLUGIN_SCREENSHOT_PLUGIN_H_
