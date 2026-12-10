import 'dart:async';

import 'package:flutter/foundation.dart';
import 'package:flutter/material.dart';
import 'package:webview_flutter/webview_flutter.dart';

import 'green_estimate.dart';

/// The simulated green (assets/green/index.html), following [green].
class GreenView extends StatefulWidget {
  const GreenView({super.key, required this.green});

  final ValueListenable<GreenSnapshot> green;

  @override
  State<GreenView> createState() => _GreenViewState();
}

class _GreenViewState extends State<GreenView> {
  WebViewController? _controller;
  String? _error;
  bool _loaded = false;
  bool _sending = false;
  bool _resend = false;

  @override
  void initState() {
    super.initState();
    widget.green.addListener(_push);
    if (defaultTargetPlatform == TargetPlatform.iOS) _load();
  }

  Future<void> _load() async {
    try {
      final controller = WebViewController();
      await controller.setJavaScriptMode(JavaScriptMode.unrestricted);
      await controller.setNavigationDelegate(NavigationDelegate(
        onPageFinished: (_) {
          _loaded = true;
          _push();
        },
      ));
      await controller.loadFlutterAsset('assets/green/index.html');
      if (mounted) setState(() => _controller = controller);
    } catch (error) {
      if (mounted) setState(() => _error = 'Could not open the green: $error');
    }
  }

  @override
  void didUpdateWidget(GreenView oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.green != widget.green) {
      oldWidget.green.removeListener(_push);
      widget.green.addListener(_push);
      _push();
    }
  }

  /// Sends the latest estimate. Updates arriving while one is in flight are
  /// folded into a single follow-up, so a slow page never builds a backlog.
  Future<void> _push() async {
    final controller = _controller;
    if (!_loaded || controller == null) return;
    if (_sending) {
      _resend = true;
      return;
    }
    _sending = true;
    try {
      do {
        _resend = false;
        final json = widget.green.value.toJson();
        await controller.runJavaScript(
            '(()=>{const m=$json;window.setGreen(m.h,m.known)})()');
      } while (_resend && mounted);
    } catch (error) {
      debugPrint('Could not update the green: $error');
    } finally {
      _sending = false;
    }
  }

  @override
  void dispose() {
    widget.green.removeListener(_push);
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    if (defaultTargetPlatform != TargetPlatform.iOS) {
      return const Center(child: Text('The green preview runs on iPhone or in Chrome.'));
    }
    if (_error != null) return Center(child: Text(_error!));
    final controller = _controller;
    if (controller == null) return const Center(child: CircularProgressIndicator());
    return WebViewWidget(controller: controller);
  }
}
