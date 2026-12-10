import 'dart:async';
import 'dart:js_interop';

import 'package:actuator_controller/ble/actuator_ble_service.dart';
import 'package:flutter/material.dart';
import 'package:web/web.dart' as web;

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
  late final StreamSubscription<web.MessageEvent> _messages;
  web.HTMLIFrameElement? _frame;

  @override
  void initState() {
    super.initState();
    _messages = web.EventStreamProviders.messageEvent
        .forTarget(web.window)
        .listen((event) {
      if (event.origin != web.window.location.origin) return;
      final data = event.data;
      if (data.isA<JSString>() && (data as JSString).toDart == 'putt-ended') {
        unawaited(_handlePuttEnded());
      }
    });
  }

  @override
  void didUpdateWidget(TrackerView oldWidget) {
    super.didUpdateWidget(oldWidget);
    if (oldWidget.lastResult == null && widget.lastResult != null) {
      _sendResult(widget.lastResult);
    }
  }

  Future<void> _handlePuttEnded() async {
    final result = await widget.onPuttEnded();
    if (mounted) _sendResult(result);
  }

  void _sendResult(PuttResult? result) {
    _frame?.contentWindow?.postMessage(
      'putt-result:${trackerResult(result)}'.toJS,
      web.window.location.origin.toJS,
    );
  }

  @override
  void dispose() {
    unawaited(_messages.cancel());
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    return HtmlElementView.fromTagName(
      tagName: 'iframe',
      onElementCreated: (element) {
        final frame = element as web.HTMLIFrameElement;
        _frame = frame;
        frame
          ..title = 'Putt tracker'
          ..allow = 'camera'
          ..src = 'assets/assets/tracker/index.html';
        frame.style
          ..width = '100%'
          ..height = '100%'
          ..border = '0';
      },
    );
  }
}
