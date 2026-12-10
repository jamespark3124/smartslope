import 'dart:js_interop';

import 'package:flutter/foundation.dart';
import 'package:flutter/material.dart';
import 'package:web/web.dart' as web;

import 'green_estimate.dart';

/// The simulated green (assets/green/index.html), following [green].
class GreenView extends StatefulWidget {
  const GreenView({super.key, required this.green});

  final ValueListenable<GreenSnapshot> green;

  @override
  State<GreenView> createState() => _GreenViewState();
}

class _GreenViewState extends State<GreenView> {
  web.HTMLIFrameElement? _frame;

  @override
  void initState() {
    super.initState();
    widget.green.addListener(_push);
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

  void _push() {
    _frame?.contentWindow?.postMessage(
      'green:${widget.green.value.toJson()}'.toJS,
      web.window.location.origin.toJS,
    );
  }

  @override
  void dispose() {
    widget.green.removeListener(_push);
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
          ..title = 'Putting green'
          ..src = 'assets/assets/green/index.html'
          ..onload = ((web.Event _) => _push()).toJS;
        frame.style
          ..width = '100%'
          ..height = '100%'
          ..border = '0';
      },
    );
  }
}
