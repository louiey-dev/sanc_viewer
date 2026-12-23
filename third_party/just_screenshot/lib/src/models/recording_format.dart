/// Output format for screen recording.
enum RecordingFormat {
  /// H.264 video with optional WASAPI loopback AAC audio.
  mp4,

  /// Animated GIF89a with configurable frame rate.
  gif;

  String toWireValue() => name;

  static RecordingFormat fromWireValue(String value) => switch (value) {
    'gif' => RecordingFormat.gif,
    _ => RecordingFormat.mp4,
  };
}
