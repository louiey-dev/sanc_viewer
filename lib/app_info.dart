import 'package:flutter_riverpod/flutter_riverpod.dart';
import 'package:package_info_plus/package_info_plus.dart';

const appName = 'sanc_viewer';
const appRepositoryUrl = 'https://github.com/louiey-dev/sanc_viewer';

/// Loads application metadata (version, build number, app name) from the
/// platform bundle, which Flutter populates from `pubspec.yaml`.
final packageInfoProvider = FutureProvider<PackageInfo>((ref) {
  return PackageInfo.fromPlatform();
});
