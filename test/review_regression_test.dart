import 'dart:io';
import 'package:flutter/material.dart';
import 'package:flutter/services.dart';
import 'package:just_screenshot/screenshot.dart' as native_capture;
import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:sanc_viewer/app_settings.dart';
import 'package:sanc_viewer/image_playback.dart';
import 'package:sanc_viewer/viewer_page.dart';
import 'package:sanc_viewer/viewer_support.dart';
import 'package:window_manager/window_manager.dart';
import 'test_images.dart';

class _Capture extends Fake implements native_capture.Screenshot {
  _Capture(this.result, {this.fail = false});
  native_capture.CapturedData? result;
  bool fail;
  int calls = 0;
  native_capture.ScreenshotMode? mode;

  @override
  Stream<native_capture.RecordingResult> get onRecordingFinished =>
      const Stream<native_capture.RecordingResult>.empty();

  @override
  Future<native_capture.CapturedData?> capture({
    required native_capture.ScreenshotMode mode,
    bool includeCursor = false,
    int? displayId,
  }) async {
    calls++;
    this.mode = mode;
    if (fail) throw PlatformException(code: 'CAPTURE_FAILED');
    return result;
  }
}

class _FakePaintLauncher extends PaintLauncher {
  bool result = true;
  final List<String> openedPaths = [];

  @override
  Future<bool> open(String imagePath) async {
    openedPaths.add(imagePath);
    return result;
  }
}

Future<void> spin(WidgetTester tester, [int times = 40]) async {
  for (var i = 0; i < times; i++) {
    await tester.runAsync(
      () => Future<void>.delayed(const Duration(milliseconds: 10)),
    );
    await tester.pump(const Duration(milliseconds: 10));
  }
}

Future<void> pumpCapture(WidgetTester tester) async {
  for (var i = 0; i < 8; i++) {
    await tester.pump(const Duration(milliseconds: 250));
    await tester.runAsync(
      () => Future<void>.delayed(const Duration(milliseconds: 10)),
    );
  }
}

void main() {
  const windowChannel = MethodChannel('window_manager');
  for (final outcome in ['screen', 'region', 'window', 'cancel', 'failure']) {
    testWidgets('Native capture $outcome updates the viewer', (tester) async {
      final events = <String>[];
      tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
        windowChannel,
        (call) async {
          events.add(call.method);
          return call.method.startsWith('is') ? false : true;
        },
      );
      addTearDown(
        () => tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
          windowChannel,
          null,
        ),
      );
      final successful =
          outcome == 'screen' || outcome == 'region' || outcome == 'window';
      final capture = _Capture(
        successful
            ? native_capture.CapturedData(
                width: 1,
                height: 1,
                bytes: twoFrameGif(),
              )
            : null,
        fail: outcome == 'failure',
      );
      await tester.pumpWidget(
        ProviderScope(
          overrides: [desktopScreenshotProvider.overrideWithValue(capture)],
          child: const MaterialApp(home: ViewerPage()),
        ),
      );
      if (outcome == 'screen' || outcome == 'window') {
        await tester.tap(find.byIcon(Icons.crop_free_rounded));
        await tester.pump();
        await tester.tap(
          find.text(
          outcome == 'screen' ? 'Capture screen' : 'Capture window',
          ),
        );
      } else {
        await tester.sendKeyDownEvent(LogicalKeyboardKey.controlLeft);
        await tester.sendKeyDownEvent(LogicalKeyboardKey.shiftLeft);
        await tester.sendKeyEvent(LogicalKeyboardKey.keyC);
        await tester.sendKeyUpEvent(LogicalKeyboardKey.shiftLeft);
        await tester.sendKeyUpEvent(LogicalKeyboardKey.controlLeft);
      }
      await pumpCapture(tester);
      expect(capture.calls, 1);
      expect(capture.mode, switch (outcome) {
        'screen' => native_capture.ScreenshotMode.screen,
        'window' => native_capture.ScreenshotMode.window,
        _ => native_capture.ScreenshotMode.region,
      });
      expect(events, contains('minimize'));
      expect(events, contains('show'));
      expect(find.text('Save'), successful ? findsOneWidget : findsNothing);
      if (Platform.isWindows) {
        expect(find.text('Paint'), successful ? findsOneWidget : findsNothing);
      }
      expect(
        find.byType(PlaybackImage),
        successful ? findsOneWidget : findsNothing,
      );
      expect(
        find.text('Capture failed. Please try again.'),
        outcome == 'failure' ? findsOneWidget : findsNothing,
      );
      await tester.pumpWidget(const SizedBox());
      expect(tester.takeException(), isNull);
    });
  }

  testWidgets('A cancelled capture allows another capture', (tester) async {
    tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
      windowChannel,
      (call) async => call.method.startsWith('is') ? false : true,
    );
    addTearDown(
      () => tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
        windowChannel,
        null,
      ),
    );
    final capture = _Capture(null);
    await tester.pumpWidget(
      ProviderScope(
        overrides: [desktopScreenshotProvider.overrideWithValue(capture)],
        child: const MaterialApp(home: ViewerPage()),
      ),
    );
    Future<void> trigger() async {
      await tester.sendKeyDownEvent(LogicalKeyboardKey.controlLeft);
      await tester.sendKeyDownEvent(LogicalKeyboardKey.shiftLeft);
      await tester.sendKeyEvent(LogicalKeyboardKey.keyC);
      await tester.sendKeyUpEvent(LogicalKeyboardKey.shiftLeft);
      await tester.sendKeyUpEvent(LogicalKeyboardKey.controlLeft);
      await pumpCapture(tester);
    }

    await trigger();
    expect(capture.calls, 1);
    capture.result = native_capture.CapturedData(
      width: 1,
      height: 1,
      bytes: twoFrameGif(),
    );
    await trigger();
    expect(capture.calls, 2);
    expect(find.text('Save'), findsOneWidget);
    await tester.pumpWidget(const SizedBox());
    expect(tester.takeException(), isNull);
  });

  testWidgets(
    'Paint button launches Paint with captured image and reports failure',
    (tester) async {
      tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
        windowChannel,
        (call) async => call.method.startsWith('is') ? false : true,
      );
      addTearDown(
        () => tester.binding.defaultBinaryMessenger.setMockMethodCallHandler(
          windowChannel,
          null,
        ),
      );
      final capturedBytes = twoFrameGif();
      final capture = _Capture(
        native_capture.CapturedData(width: 1, height: 1, bytes: capturedBytes),
      );
      final paintLauncher = _FakePaintLauncher();
      await tester.pumpWidget(
        ProviderScope(
          overrides: [
            desktopScreenshotProvider.overrideWithValue(capture),
            paintLauncherProvider.overrideWithValue(paintLauncher),
          ],
          child: const MaterialApp(home: ViewerPage()),
        ),
      );
      expect(find.text('Paint'), findsNothing);

      await tester.sendKeyDownEvent(LogicalKeyboardKey.controlLeft);
      await tester.sendKeyDownEvent(LogicalKeyboardKey.shiftLeft);
      await tester.sendKeyEvent(LogicalKeyboardKey.keyC);
      await tester.sendKeyUpEvent(LogicalKeyboardKey.shiftLeft);
      await tester.sendKeyUpEvent(LogicalKeyboardKey.controlLeft);
      await pumpCapture(tester);

      expect(find.text('Save'), findsOneWidget);
      expect(find.text('Paint'), findsOneWidget);

      await tester.ensureVisible(find.text('Paint'));
      await tester.pumpAndSettle();
      await tester.tap(find.text('Paint'));
      await spin(tester);

      expect(paintLauncher.openedPaths, hasLength(1));
      final openedFile = File(paintLauncher.openedPaths.single);
      addTearDown(() {
        if (openedFile.existsSync()) openedFile.deleteSync();
      });
      expect(openedFile.existsSync(), isTrue);
      expect(openedFile.readAsBytesSync(), capturedBytes);

      paintLauncher.result = false;
      await tester.tap(find.text('Paint'));
      await spin(tester);
      expect(find.text('Could not open Paint.'), findsOneWidget);
      for (final path in paintLauncher.openedPaths) {
        final file = File(path);
        if (file.existsSync()) file.deleteSync();
      }

      await tester.pumpWidget(const SizedBox());
      expect(tester.takeException(), isNull);
    },
    skip: !Platform.isWindows,
  );
  testWidgets('A completed non-looping GIF can be replayed', (tester) async {
    final bytes = twoFrameGif().toList()..removeRange(19, 38);
    final playback = ImagePlayback();
    await tester.pumpWidget(
      MaterialApp(
        home: PlaybackImage(
          bytes: Uint8List.fromList(bytes),
          playback: playback,
          onPixel: (_) {},
        ),
      ),
    );
    await spin(tester);
    expect(playback.frameCount, 2);
    expect(playback.frame, 1);
    expect(playback.playing, isFalse);
    playback.toggle();
    final restarted = playback.playing;
    for (var i = 0; i < 30 && playback.frame != 0; i++) {
      await tester.runAsync(
        () => Future<void>.delayed(const Duration(milliseconds: 1)),
      );
      await tester.pump();
    }
    expect(
      playback.frame,
      0,
      reason: 'Replay must start with the first frame.',
    );
    await spin(tester);
    expect(playback.frame, 1);
    expect(playback.playing, isFalse);
    await tester.pumpWidget(const SizedBox());
    playback.dispose();
    expect(
      restarted,
      isTrue,
      reason: 'Play should restart a finished animation.',
    );
  });
  testWidgets('Refresh does not revert a newer user selection', (tester) async {
    final dir = Directory.systemTemp.createTempSync('sanc_review_refresh_');
    final a = File('${dir.path}/a.gif')..writeAsBytesSync(twoFrameGif());
    File('${dir.path}/b.gif').writeAsBytesSync(twoFrameGif());
    final settings = AppSettings()..update(folder: dir.path, image: a.path);
    await tester.pumpWidget(
      ProviderScope(
        overrides: [appSettingsProvider.overrideWithValue(settings)],
        child: const MaterialApp(home: ViewerPage()),
      ),
    );
    await spin(tester);
    final state = tester.state(find.byType(ViewerPage)) as WindowListener;
    state.onWindowFocus();
    final tile = find.ancestor(
      of: find.text('b.gif'),
      matching: find.byType(ListTile),
    );
    tester.widget<ListTile>(tile).onTap!();
    await spin(tester);
    final selected = settings.image;
    await tester.pumpWidget(const SizedBox());
    await tester.runAsync(
      () => Future<void>.delayed(const Duration(milliseconds: 30)),
    );
    dir.deleteSync(recursive: true);
    expect(
      selected,
      endsWith('b.gif'),
      reason: 'Async refresh must preserve the newer user selection.',
    );
  });
}
