import 'screenshot_platform_interface.dart';
import 'src/models/captured_data.dart';
import 'src/models/recording_format.dart';
import 'src/models/recording_result.dart';
import 'src/models/screenshot_mode.dart';

// Export public models
export 'src/models/captured_data.dart';
export 'src/models/recording_format.dart';
export 'src/models/recording_result.dart';
export 'src/models/screenshot_exception.dart';
export 'src/models/screenshot_mode.dart';

/// Screenshot & screen recording plugin singleton.
class Screenshot {
  Screenshot._();

  /// Singleton instance.
  static final Screenshot instance = Screenshot._();

  Future<CapturedData?> capture({
    required ScreenshotMode mode,
    bool includeCursor = false,
    int? displayId,
  }) {
    return ScreenshotPlatform.instance.capture(
      mode: mode,
      includeCursor: includeCursor,
      displayId: displayId,
    );
  }

  /// Starts a screen, window, or region recording to [outputPath].
  /// Returns null if the user cancels target selection.
  Future<RecordingSession?> startRecording({
    required ScreenshotMode mode,
    required RecordingFormat format,
    required String outputPath,
    int fps = 30,
    bool includeAudio = true,
    bool includeCursor = true,
  }) {
    return ScreenshotPlatform.instance.startRecording(
      mode: mode,
      format: format,
      outputPath: outputPath,
      fps: fps,
      includeAudio: includeAudio,
      includeCursor: includeCursor,
    );
  }

  /// Stops an active recording and returns the finalized result.
  Future<RecordingResult?> stopRecording() {
    return ScreenshotPlatform.instance.stopRecording();
  }

  /// Emits when a recording finishes via the native floating Stop bar or when
  /// a tracked window closes.
  Stream<RecordingResult> get onRecordingFinished =>
      ScreenshotPlatform.instance.onRecordingFinished;
}
