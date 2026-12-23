import 'recording_format.dart';

/// Metadata returned when a recording starts.
class RecordingSession {
  const RecordingSession({
    required this.outputPath,
    required this.width,
    required this.height,
  });

  final String outputPath;
  final int width;
  final int height;

  factory RecordingSession.fromMap(Map<Object?, Object?> map) {
    return RecordingSession(
      outputPath: map['outputPath'] as String? ?? '',
      width: (map['width'] as num?)?.toInt() ?? 0,
      height: (map['height'] as num?)?.toInt() ?? 0,
    );
  }
}

/// Result returned when a recording stops and finalizes.
class RecordingResult {
  const RecordingResult({
    required this.success,
    required this.outputPath,
    required this.width,
    required this.height,
    required this.durationMs,
    required this.frameCount,
    required this.format,
    this.error,
  });

  final bool success;
  final String outputPath;
  final int width;
  final int height;
  final int durationMs;
  final int frameCount;
  final RecordingFormat format;
  final String? error;

  factory RecordingResult.fromMap(Map<Object?, Object?> map) {
    return RecordingResult(
      success: map['success'] == true,
      outputPath: map['outputPath'] as String? ?? '',
      width: (map['width'] as num?)?.toInt() ?? 0,
      height: (map['height'] as num?)?.toInt() ?? 0,
      durationMs: (map['durationMs'] as num?)?.toInt() ?? 0,
      frameCount: (map['frameCount'] as num?)?.toInt() ?? 0,
      format: RecordingFormat.fromWireValue(map['format'] as String? ?? 'mp4'),
      error: map['error'] as String?,
    );
  }
}
