import 'dart:async';

import 'package:actuator_controller/ble/actuator_ble_service.dart';
import 'package:flutter/foundation.dart';
import 'package:flutter/material.dart';
import 'package:webview_flutter/webview_flutter.dart';
import 'package:webview_flutter_wkwebview/webview_flutter_wkwebview.dart';

import 'tracker_result.dart';

class TrackerView extends StatefulWidget {
  const TrackerView({super.key, required this.onPuttEnded, this.lastResult});

  /// Called once per putt, when the tracker sees the ball stop or leave the
  /// mat. Completes with the main board's result, or null if there is none.
  final Future<PuttResult?> Function() onPuttEnded;

  /// The board's result for the latest putt, null while it is unscored. The
  /// tracker stops tracing as soon as a result arrives.
  final PuttResult? lastResult;

  @override
  State<TrackerView> createState() => _TrackerViewState();
}

class _TrackerViewState extends State<TrackerView> {
  WebViewController? _controller;
  String? _error;

  @override
  void initState() {
    super.initState();
    if (defaultTargetPlatform == TargetPlatform.iOS) _load();
  }

  Future<void> _load() async {
    try {
      final controller = WebViewController.fromPlatformCreationParams(
        WebKitWebViewControllerCreationParams(allowsInlineMediaPlayback: true),
        // iOS asks for camera access once and remembers it. Without this, the web
        // view also asks every time the tracker page loads. The page is bundled
        // with the app, so it can be trusted with the camera.
        onPermissionRequest: (request) {
          final cameraOnly = request.types.every(
            (type) => type == WebViewPermissionResourceType.camera,
          );
          unawaited(cameraOnly ? request.grant() : request.deny());
        },
      );
      await controller.setJavaScriptMode(JavaScriptMode.unrestricted);
      // Must be added before the page loads. The name is used in index.html.
      await controller.addJavaScriptChannel(
        'PuttTracker',
        onMessageReceived: (message) {
          if (mounted && message.message == 'ended') {
            unawaited(_handlePuttEnded());
          }
        },
      );
      await controller.loadFlutterAsset('assets/tracker/index.html');
      if (mounted) setState(() => _controller = controller);
    } catch (error) {
      if (mounted) setState(() => _error = 'Could not open the tracker: $error');
    }
  }

  @override
  void didUpdateWidget(TrackerView oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.lastResult == null && widget.lastResult != null) {
      unawaited(_sendResult(widget.lastResult));
    }
  }

  Future<void> _handlePuttEnded() async {
    final result = await widget.onPuttEnded();
    if (mounted) await _sendResult(result);
  }

  Future<void> _sendResult(PuttResult? result) async {
    try {
      await _controller?.runJavaScript("boardResult('${trackerResult(result)}')");
    } catch (error) {
      debugPrint('Could not send the result to the tracker: $error');
    }
  }

  @override
  Widget build(BuildContext context) {
    if (defaultTargetPlatform != TargetPlatform.iOS) {
      return const Center(child: Text('Open Replay Putt on iPhone or in Chrome.'));
    }
    if (_error != null) return Center(child: Text(_error!));
    final controller = _controller;
    if (controller == null) return const Center(child: CircularProgressIndicator());
    return WebViewWidget(controller: controller);
  }
}
