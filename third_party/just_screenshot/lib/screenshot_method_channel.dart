import 'dart:async';

import 'package:flutter/foundation.dart';
import 'package:flutter/services.dart';

import 'screenshot_platform_interface.dart';
import 'src/models/captured_data.dart';
import 'src/models/capture_request.dart';
import 'src/models/recording_format.dart';
import 'src/models/recording_result.dart';
import 'src/models/screenshot_exception.dart';
import 'src/models/screenshot_mode.dart';

/// An implementation of [ScreenshotPlatform] that uses method channels.
class MethodChannelScreenshot extends ScreenshotPlatform {
  /// The method channel used to interact with the native platform.
  @visibleForTesting
  final MethodChannel methodChannel = const MethodChannel(
    'dev.flutter.screenshot',
  );

  final StreamController<RecordingResult> _recordingFinishedController =
      StreamController<RecordingResult>.broadcast();
  bool _handlerRegistered = false;

  void _ensureHandlerRegistered() {
    if (_handlerRegistered) return;
    _handlerRegistered = true;
    methodChannel.setMethodCallHandler(_handleNativeCall);
  }

  Future<void> _handleNativeCall(MethodCall call) async {
    if (call.method == 'onRecordingFinished') {
      final Object? args = call.arguments;
      if (args is Map<Object?, Object?>) {
        _recordingFinishedController.add(RecordingResult.fromMap(args));
      }
    }
  }

  @override
  Stream<RecordingResult> get onRecordingFinished {
    _ensureHandlerRegistered();
    return _recordingFinishedController.stream;
  }

  @override
  Future<CapturedData?> capture({
    required ScreenshotMode mode,
    bool includeCursor = false,
    int? displayId,
  }) async {
    try {
      // Create request and serialize to map
      final CaptureRequest request = CaptureRequest(
        mode: mode,
        includeCursor: includeCursor,
        displayId: displayId,
      );

      final Map<String, dynamic> arguments = request.toMap();

      // Invoke platform method
      final Map<Object?, Object?>? result = await methodChannel
          .invokeMethod<Map<Object?, Object?>>('capture', arguments);

      // Handle null result (cancellation)
      if (result == null) {
        return null;
      }

      // Deserialize response
      return CapturedData.fromMap(result);
    } on PlatformException catch (e) {
      // Map PlatformException to ScreenshotException
      throw ScreenshotException.fromPlatformException(
        code: e.code,
        message: e.message,
        details: e.details,
      );
    }
  }

  @override
  Future<RecordingSession?> startRecording({
    required ScreenshotMode mode,
    required RecordingFormat format,
    required String outputPath,
    int fps = 30,
    bool includeAudio = true,
    bool includeCursor = true,
  }) async {
    _ensureHandlerRegistered();
    try {
      final Map<Object?, Object?>? result = await methodChannel
          .invokeMethod<Map<Object?, Object?>>(
            'startRecording',
            <String, dynamic>{
              'mode': mode.name,
              'format': format.toWireValue(),
              'outputPath': outputPath,
              'fps': fps,
              'includeAudio': includeAudio,
              'includeCursor': includeCursor,
            },
          );
      if (result == null) return null;
      return RecordingSession.fromMap(result);
    } on PlatformException catch (e) {
      throw ScreenshotException.fromPlatformException(
        code: e.code,
        message: e.message,
        details: e.details,
      );
    }
  }

  @override
  Future<RecordingResult?> stopRecording() async {
    try {
      final Map<Object?, Object?>? result = await methodChannel
          .invokeMethod<Map<Object?, Object?>>('stopRecording');
      if (result == null) return null;
      return RecordingResult.fromMap(result);
    } on PlatformException catch (e) {
      throw ScreenshotException.fromPlatformException(
        code: e.code,
        message: e.message,
        details: e.details,
      );
    }
  }
}
