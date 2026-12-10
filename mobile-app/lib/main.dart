import 'dart:async';

import 'package:actuator_controller/ble/actuator_ble_service.dart';
import 'package:flutter/foundation.dart';
import 'package:flutter/material.dart';
import 'package:shared_preferences/shared_preferences.dart';
import 'green/green_estimate.dart';
import 'green/green_view_native.dart' if (dart.library.js_interop) 'green/green_view_web.dart';
import 'replay/tracker_native.dart' if (dart.library.js_interop) 'replay/tracker_web.dart';

const _ink = Color(0xFF18312B);
const _green = Color(0xFF3C805D);
const _greenSurface = Color(0xFF4B966A);
const _page = Color(0xFFF4F6F3);

void main() {
  runApp(const ActuatorControllerApp());
}

class ActuatorControllerApp extends StatelessWidget {
  const ActuatorControllerApp({super.key});

  @override
  Widget build(BuildContext context) {
    return MaterialApp(
      title: 'Green Control',
      debugShowCheckedModeBanner: false,
      theme: ThemeData(
        colorScheme: ColorScheme.fromSeed(
          seedColor: _green,
          surface: _page,
        ),
        scaffoldBackgroundColor: _page,
        useMaterial3: true,
      ),
      home: const GreenControlShell(),
    );
  }
}

class GreenControlShell extends StatefulWidget {
  const GreenControlShell({super.key});

  @override
  State<GreenControlShell> createState() => _GreenControlShellState();
}

class _GreenControlShellState extends State<GreenControlShell>
    with WidgetsBindingObserver {
  int _selectedPage = 0;
  bool _isConnected = false;
  bool _isScanning = false;
  ActuatorGameState _gameState = ActuatorGameState.unknown;
  MainBoardStatus? _boardStatus;
  final ActuatorBleService _ble = ActuatorBleService();
  final Map<String, String?> _actuatorMotion = {
    'A1': null,
    'A2': null,
    'A3': null,
  };

  /// Estimated actuator positions, and what the simulated green shows.
  GreenEstimate _estimate = GreenEstimate();
  late final ValueNotifier<GreenSnapshot> _greenSim =
      ValueNotifier(GreenSnapshot.of(_estimate, DateTime.now()));
  Timer? _greenTicker;
  SharedPreferences? _prefs;
  final Map<String, int> _moveIds = {};

  /// Flatten: the actuator being retracted, and which press of how many.
  String? _homingActuator;
  String _homingProgress = '';
  bool _homingAbort = false;
  Completer<void>? _homingWait;
  bool _askedToFlatten = false;

  @override
  void initState() {
    super.initState();
    WidgetsBinding.instance.addObserver(this);
    _ble.addListener(_handleBleStateChanged);
    unawaited(_loadEstimate());
  }

  static const _inchesKey = 'green.inches';
  static const _knownKey = 'green.known';

  Future<void> _loadEstimate() async {
    try {
      final prefs = await SharedPreferences.getInstance();
      _prefs = prefs;
      final inches = prefs.getStringList(_inchesKey);
      final known = prefs.getStringList(_knownKey) ?? const [];
      if (!mounted || inches == null || _estimate.isMoving ||
          _homingActuator != null) {
        return;
      }
      _estimate = GreenEstimate(
        inches: {
          for (var i = 0; i < GreenEstimate.actuators.length && i < inches.length; i++)
            GreenEstimate.actuators[i]: double.tryParse(inches[i]) ?? 0,
        },
        known: known.where(GreenEstimate.actuators.contains).toSet(),
      );
      _settle();
    } catch (error) {
      debugPrint('Could not load the green estimate: $error');
    }
  }

  /// Shows and saves the estimate after a move starts, stops or is homed.
  void _settle() {
    if (!mounted) return;
    _greenSim.value = GreenSnapshot.of(_estimate, DateTime.now());
    if (_estimate.isMoving) {
      _greenTicker ??= Timer.periodic(const Duration(milliseconds: 33), (_) {
        _greenSim.value = GreenSnapshot.of(_estimate, DateTime.now());
        if (!_estimate.isMoving) {
          _greenTicker?.cancel();
          _greenTicker = null;
        }
      });
      return;
    }
    final prefs = _prefs;
    if (prefs == null) return;
    unawaited(prefs.setStringList(_inchesKey, [
      for (final a in GreenEstimate.actuators) _estimate.settled(a).toString(),
    ]));
    unawaited(prefs.setStringList(_knownKey, [
      for (final a in GreenEstimate.actuators)
        if (_estimate.isKnown(a)) a,
    ]));
  }

  /// The actuator stopped (or never started): clear its button and fold the
  /// move into the estimate.
  void _endMotion(String actuator) {
    _actuatorMotion[actuator] = null;
    _estimate.stop(actuator, DateTime.now());
  }

  void _handleBleStateChanged() {
    if (!mounted) return;
    final previousStatus = _boardStatus;
    final result = _ble.status?.lastResult;
    if (previousStatus != null &&
        previousStatus.lastResult == null &&
        result != null) {
      _showMessage(result == PuttResult.made ? 'Putt made!' : 'Putt missed.');
    }
    final canMoveActuators = _ble.canMoveActuators;
    final movingActuators = _actuatorMotion.entries
        .where((entry) => entry.value != null)
        .map((entry) => entry.key)
        .toList();
    setState(() {
      _isConnected = _ble.isConnected;
      _isScanning = _ble.isScanning;
      _gameState = _ble.gameState;
      _boardStatus = _ble.status;
      if (!canMoveActuators) movingActuators.forEach(_endMotion);
    });
    if (!canMoveActuators) {
      _abortHoming();
      _settle();
    }
    if (!canMoveActuators && _ble.isConnected) {
      for (final actuator in movingActuators) {
        unawaited(_sendStopMotion(actuator));
      }
    }
    if (!_ble.isConnected) _askedToFlatten = false;
    if (canMoveActuators &&
        !_estimate.allKnown &&
        !_askedToFlatten &&
        _homingActuator == null) {
      _askedToFlatten = true;
      WidgetsBinding.instance.addPostFrameCallback((_) {
        if (mounted) unawaited(_onFlattenPressed(positionUnknown: true));
      });
    }
  }

  @override
  void didChangeAppLifecycleState(AppLifecycleState state) {
    if (state == AppLifecycleState.inactive ||
        state == AppLifecycleState.paused ||
        state == AppLifecycleState.detached) {
      _abortHoming();
      for (final actuator in _actuatorMotion.keys.toList()) {
        _stopMotion(actuator);
      }
    }
  }

  void _startMotion(String actuator, String direction) {
    if (!_ble.canMoveActuators) {
      _showMessage(!_ble.isConnected
          ? 'Connect to the PSoC 6 before moving an actuator.'
          : _ble.gameState == ActuatorGameState.unknown
              ? 'Waiting for the PSoC 6 game state.'
              : 'Actuators are locked while a putt is in progress.');
      return;
    }
    if (_homingActuator != null || _actuatorMotion[actuator] != null) return;
    setState(() => _actuatorMotion[actuator] = direction);
    final id = _estimate.start(actuator, direction, DateTime.now());
    _moveIds[actuator] = id;
    _settle();
    unawaited(_sendStartMotion(actuator, direction, id));
  }

  Future<void> _sendStartMotion(String actuator, String direction, int id) async {
    try {
      if (direction == 'extend') {
        await _ble.startExtend(actuator);
      } else {
        await _ble.startRetract(actuator);
      }
    } catch (error) {
      if (!mounted) return;
      // The board never started this move, so it must not count.
      _estimate.discard(actuator, id);
      if (_actuatorMotion[actuator] == direction && _moveIds[actuator] == id) {
        setState(() => _actuatorMotion[actuator] = null);
      }
      _settle();
      _showMessage('Could not start $actuator: $error');
    }
  }

  void _stopMotion(String actuator) {
    if (_actuatorMotion[actuator] == null || _homingActuator == actuator) return;
    setState(() => _endMotion(actuator));
    _settle();
    if (_ble.isConnected) unawaited(_sendStopMotion(actuator));
  }

  /// Retracts each actuator to its end stop, one at a time so only one motor
  /// draws current, then treats it as 0 in. See [homingPresses] for the timing.
  Future<void> _onFlattenPressed({bool positionUnknown = false}) async {
    if (_homingActuator != null || !_ble.canMoveActuators) return;
    final presses = homingPresses();
    final perActuator = presses.fold(Duration.zero, (a, b) => a + b) +
        ActuatorTiming.homingPause * presses.length;
    final seconds =
        (perActuator.inMilliseconds * GreenEstimate.actuators.length / 1000).round();
    final unknown = GreenEstimate.actuators.where((a) => !_estimate.isKnown(a));
    final confirmed = await showDialog<bool>(
      context: context,
      builder: (context) => AlertDialog(
        title: Text(positionUnknown ? 'Green position unknown' : 'Flatten the green?'),
        content: Text(
          '${positionUnknown ? 'The app does not know where ${unknown.join(', ')} '
              '${unknown.length == 1 ? 'is' : 'are'}. ' : ''}'
          'Flatten retracts A1, A2 and A3 all the way, one at a time, '
          'which takes about $seconds seconds. Keep clear of the green.',
        ),
        actions: [
          TextButton(
            onPressed: () => Navigator.of(context).pop(false),
            child: Text(positionUnknown ? 'Later' : 'Cancel'),
          ),
          TextButton(
            onPressed: () => Navigator.of(context).pop(true),
            child: const Text('Flatten'),
          ),
        ],
      ),
    );
    if (confirmed != true || !mounted) return;
    await _flatten(presses);
  }

  Future<void> _flatten(List<Duration> presses) async {
    if (_homingActuator != null ||
        !_ble.canMoveActuators ||
        _actuatorMotion.values.any((m) => m != null)) {
      return;
    }
    _homingAbort = false;
    String? current;
    try {
      for (final actuator in GreenEstimate.actuators) {
        current = actuator;
        for (var i = 0; i < presses.length; i++) {
          if (_homingAbort || !mounted || !_ble.canMoveActuators) {
            throw const _FlattenStopped();
          }
          setState(() {
            _homingActuator = actuator;
            _homingProgress = 'press ${i + 1} of ${presses.length}';
            _actuatorMotion[actuator] = 'retract';
          });
          final id = _estimate.start(actuator, 'retract', DateTime.now());
          _settle();
          try {
            await _ble.startRetract(actuator);
          } catch (_) {
            _estimate.discard(actuator, id);
            rethrow;
          }
          await _homingDelay(presses[i]);
          final cutShort = _homingAbort;
          if (mounted) setState(() => _endMotion(actuator));
          _settle();
          if (_ble.isConnected) await _ble.stop(actuator);
          if (cutShort) throw const _FlattenStopped();
          await _homingDelay(ActuatorTiming.homingPause);
        }
        _estimate.setHomed(actuator);
        current = null;
        _settle();
      }
      if (mounted) _showMessage('Green flattened.');
    } catch (error) {
      if (current != null) {
        _estimate.setUnknown(current);
        if (_actuatorMotion[current] != null) {
          _endMotion(current);
          if (_ble.isConnected) unawaited(_sendStopMotion(current));
        }
      }
      _settle();
      if (mounted) {
        _showMessage(error is _FlattenStopped
            ? 'Flatten stopped. ${current ?? 'The green'} position unknown.'
            : 'Flatten failed: $error');
      }
    } finally {
      _homingWait = null;
      if (mounted) {
        setState(() => _homingActuator = null);
      } else {
        _homingActuator = null;
      }
    }
  }

  /// Waits [duration], or less if the flatten is stopped.
  Future<void> _homingDelay(Duration duration) async {
    final wait = Completer<void>();
    _homingWait = wait;
    final timer = Timer(duration, () {
      if (!wait.isCompleted) wait.complete();
    });
    await wait.future;
    timer.cancel();
  }

  void _abortHoming() {
    if (_homingActuator == null) return;
    _homingAbort = true;
    final wait = _homingWait;
    if (wait != null && !wait.isCompleted) wait.complete();
  }

  Future<void> _sendStopMotion(String actuator) async {
    try {
      await _ble.stop(actuator);
    } catch (error) {
      if (mounted) _showMessage('Could not send stop for $actuator: $error');
    }
  }

  void _onResetPressed() {
    _abortHoming();
    if (_ble.isConnected) unawaited(_sendGameReset());
  }

  Future<void> _onResetStatsPressed() async {
    if (!_ble.isConnected) return;
    final confirmed = await showDialog<bool>(
      context: context,
      builder: (context) => AlertDialog(
        title: const Text('Reset putt stats?'),
        content: const Text(
          'This clears the makes and misses saved on the main board. '
          'It cannot be undone.',
        ),
        actions: [
          TextButton(
            onPressed: () => Navigator.of(context).pop(false),
            child: const Text('Cancel'),
          ),
          TextButton(
            onPressed: () => Navigator.of(context).pop(true),
            style: TextButton.styleFrom(
              foregroundColor: const Color(0xFF7B2929),
            ),
            child: const Text('Reset'),
          ),
        ],
      ),
    );
    if (confirmed != true || !mounted) return;
    try {
      await _ble.resetStats();
      if (mounted) _showMessage('Putt stats reset.');
    } catch (error) {
      if (mounted) _showMessage('Could not reset the stats: $error');
    }
  }

  void _onMissPressed() {
    if (_ble.isConnected) unawaited(_sendMiss());
  }

  /// The camera tracker saw the putt end; the main board's load cell decides
  /// whether it was a make or a miss.
  Future<PuttResult?> _onPuttEnded() async {
    if (!_ble.isConnected) {
      _showMessage('Putt ended, but the PSoC 6 is not connected.');
      return null;
    }
    try {
      final result = await _ble.reportPuttEnded();
      // A make or miss is announced by _handleBleStateChanged.
      if (mounted && result == null) {
        _showMessage('Putt ended without a result.');
      }
      return result;
    } catch (error) {
      if (mounted) {
        _showMessage(error is StateError
            ? 'Putt end not scored: ${error.message}'
            : 'Putt end not accepted. Check the load cell, or use MISS or RESET.');
      }
      return null;
    }
  }

  Future<void> _sendMiss() async {
    try {
      await _ble.markMiss();
    } catch (error) {
      if (mounted) {
        _showMessage(error is StateError
            ? 'Could not record a miss: ${error.message}'
            : 'Miss not accepted. The putt may already be scored or reset.');
      }
    }
  }

  Future<void> _onMutePressed() async {
    final mute = !(_boardStatus?.muted ?? false);
    try {
      await _ble.setMuted(mute);
    } catch (error) {
      if (mounted) {
        _showMessage('Could not ${mute ? 'mute' : 'unmute'} the speaker: $error');
      }
    }
  }

  Future<void> _sendGameReset() async {
    try {
      for (final actuator in _actuatorMotion.entries
          .where((entry) => entry.value != null)
          .map((entry) => entry.key)
          .toList()) {
        if (!mounted) return;
        if (_homingActuator == actuator) continue;
        setState(() => _endMotion(actuator));
        _settle();
        await _ble.stop(actuator);
      }
      if (!mounted) return;
      await _ble.resetGame();
      if (mounted) _showMessage('Reset sent. Waiting for the PSoC 6 status update.');
    } catch (error) {
      if (mounted) _showMessage('Could not reset the game: $error');
    }
  }

  Future<void> _onBluetoothPressed() async {
    if (_ble.isScanning) return;

    if (_ble.isConnected) {
      _abortHoming();
      for (final actuator in _actuatorMotion.entries
          .where((entry) => entry.value != null)
          .map((entry) => entry.key)
          .toList()) {
        if (_homingActuator == actuator) continue;
        await _sendStopMotion(actuator);
        if (!mounted) return;
        setState(() => _endMotion(actuator));
        _settle();
      }
      try {
        await _ble.disconnect();
      } catch (error) {
        if (mounted) _showMessage('Could not disconnect: $error');
      }
      return;
    }

    try {
      final peers = await _ble.scan();
      if (!mounted) return;
      if (peers.isEmpty) {
        _showMessage('No BLE devices found. Make sure the PSoC6 is advertising.');
        return;
      }

      final peer = await showModalBottomSheet<ActuatorBlePeer>(
        context: context,
        showDragHandle: true,
        builder: (context) => _BlePeerPicker(peers: peers),
      );
      if (peer == null || !mounted) return;

      await _ble.connect(peer);
      if (mounted) _showMessage('Connected to ${peer.name}.');
    } catch (error) {
      if (mounted) _showMessage('BLE connection failed: $error');
    }
  }

  void _showMessage(String message) {
    ScaffoldMessenger.maybeOf(context)
      ?..hideCurrentSnackBar()
      ..showSnackBar(SnackBar(content: Text(message)));
  }

  @override
  void dispose() {
    WidgetsBinding.instance.removeObserver(this);
    _ble.removeListener(_handleBleStateChanged);
    _abortHoming();
    _greenTicker?.cancel();
    _greenSim.dispose();
    _ble.dispose();
    super.dispose();
  }

  @override
  Widget build(BuildContext context) {
    const navigationColor = _page;

    return Scaffold(
      backgroundColor: _selectedPage == 0 ? _greenSurface : _page,
      body: SafeArea(
        child: IndexedStack(
          index: _selectedPage,
          children: [
            _ControlPage(
              green: _greenSim,
              homingActuator: _homingActuator,
              homingProgress: _homingProgress,
              onFlattenPressed: () => unawaited(_onFlattenPressed()),
              actuatorMotion: _actuatorMotion,
              isConnected: _isConnected,
              isScanning: _isScanning,
              gameState: _gameState,
              isMuted: _boardStatus?.muted ?? false,
              onMutePressed: _onMutePressed,
              onBluetoothPressed: _onBluetoothPressed,
              onResetPressed: _onResetPressed,
              onMissPressed: _onMissPressed,
              onStartMotion: _startMotion,
              onStopMotion: _stopMotion,
            ),
            Container(
              color: _page,
              child: _StatsPage(
                actuatorMotion: _actuatorMotion,
                isConnected: _isConnected,
                status: _boardStatus,
                onResetStatsPressed: _onResetStatsPressed,
              ),
            ),
            Container(
              color: _page,
              child: _selectedPage == 2
                  ? TrackerView(
                      onPuttEnded: _onPuttEnded,
                      lastResult: _boardStatus?.lastResult,
                    )
                  : const SizedBox.shrink(),
            ),
          ],
        ),
      ),
      bottomNavigationBar: NavigationBarTheme(
        data: NavigationBarThemeData(
          backgroundColor: navigationColor,
          indicatorColor: _green.withValues(alpha: .14),
          iconTheme: MaterialStateProperty.resolveWith(
            (states) => IconThemeData(
              color: states.contains(MaterialState.selected)
                  ? _green
                  : Colors.black54,
            ),
          ),
          labelTextStyle: MaterialStateProperty.resolveWith(
            (states) => TextStyle(
              color: states.contains(MaterialState.selected)
                  ? _green
                  : Colors.black54,
              fontWeight: FontWeight.w600,
            ),
          ),
        ),
        child: NavigationBar(
          backgroundColor: navigationColor,
          selectedIndex: _selectedPage,
          onDestinationSelected: (index) =>
              setState(() => _selectedPage = index),
          destinations: const [
            NavigationDestination(
              icon: Icon(Icons.tune_rounded),
              label: 'Control',
            ),
            NavigationDestination(
              icon: Icon(Icons.query_stats_rounded),
              label: 'Stats',
            ),
            NavigationDestination(
              icon: Icon(Icons.slow_motion_video_rounded),
              label: 'Replay Putt',
            ),
          ],
        ),
      ),
    );
  }
}

class _ControlPage extends StatelessWidget {
  const _ControlPage({
    required this.green,
    required this.homingActuator,
    required this.homingProgress,
    required this.onFlattenPressed,
    required this.actuatorMotion,
    required this.isConnected,
    required this.isScanning,
    required this.gameState,
    required this.isMuted,
    required this.onMutePressed,
    required this.onBluetoothPressed,
    required this.onResetPressed,
    required this.onMissPressed,
    required this.onStartMotion,
    required this.onStopMotion,
  });

  final ValueListenable<GreenSnapshot> green;
  final String? homingActuator;
  final String homingProgress;
  final VoidCallback onFlattenPressed;
  final Map<String, String?> actuatorMotion;
  final bool isConnected;
  final bool isScanning;
  final ActuatorGameState gameState;
  final bool isMuted;
  final VoidCallback onMutePressed;
  final VoidCallback onBluetoothPressed;
  final VoidCallback onResetPressed;
  final VoidCallback onMissPressed;
  final void Function(String actuator, String direction) onStartMotion;
  final void Function(String actuator) onStopMotion;

  /// Each actuator, with where it sits on the green.
  static const _rows = [
    ('A1', 'Lower right'),
    ('A2', 'Upper right'),
    ('A3', 'Left'),
  ];

  @override
  Widget build(BuildContext context) {
    final isHoming = homingActuator != null;
    final unlocked =
        isConnected && gameState == ActuatorGameState.waitingToStart;
    final canMoveActuators = unlocked && !isHoming;
    final canMarkMiss = isConnected && gameState == ActuatorGameState.inProgress;
    final canFlatten = canMoveActuators &&
        actuatorMotion.values.every((motion) => motion == null);

    return Container(
      color: _greenSurface,
      padding: const EdgeInsets.fromLTRB(12, 8, 12, 10),
      child: Column(
        children: [
          Row(
            children: [
              _muteButton(),
              const Spacer(),
              _GameLockPill(isConnected: isConnected, gameState: gameState),
              const Spacer(),
              _bluetoothButton(),
            ],
          ),
          const SizedBox(height: 8),
          Expanded(
            child: ClipRRect(
              borderRadius: BorderRadius.circular(14),
              child: ColoredBox(
                color: const Color(0xFF10191E),
                child: GreenView(green: green),
              ),
            ),
          ),
          const SizedBox(height: 8),
          ValueListenableBuilder<GreenSnapshot>(
            valueListenable: green,
            builder: (context, snapshot, _) => Column(
              children: [
                for (final (actuator, place) in _rows)
                  _ActuatorRow(
                    actuator: actuator,
                    place: place,
                    inches: snapshot.inches[actuator] ?? 0,
                    known: snapshot.known.contains(actuator),
                    homing: homingActuator == actuator ? homingProgress : null,
                    motion: actuatorMotion[actuator],
                    enabled: canMoveActuators,
                    onStartMotion: (direction) =>
                        onStartMotion(actuator, direction),
                    onStopMotion: () => onStopMotion(actuator),
                  ),
              ],
            ),
          ),
          const SizedBox(height: 4),
          Row(
            children: [
              Expanded(
                child: _ActionButton(
                  label: 'MISS',
                  icon: Icons.close_rounded,
                  tooltip: 'Score the current putt as a miss.',
                  background: const Color(0xFF7B2929)
                      .withValues(alpha: canMarkMiss ? .55 : .15),
                  onPressed: canMarkMiss ? onMissPressed : null,
                ),
              ),
              const SizedBox(width: 8),
              Expanded(
                child: _ActionButton(
                  label: 'RESET',
                  icon: Icons.restart_alt_rounded,
                  tooltip: 'Clear the current putt and unlock actuators.',
                  background: Colors.black.withValues(alpha: .12),
                  onPressed: isConnected ? onResetPressed : null,
                ),
              ),
              const SizedBox(width: 8),
              Expanded(
                child: _ActionButton(
                  label: isHoming ? 'FLATTENING' : 'FLATTEN',
                  icon: Icons.vertical_align_bottom_rounded,
                  tooltip: 'Retract every actuator all the way, one at a time.',
                  background: const Color(0xFF426E86)
                      .withValues(alpha: canFlatten ? .55 : .15),
                  onPressed: canFlatten ? onFlattenPressed : null,
                ),
              ),
            ],
          ),
        ],
      ),
    );
  }

  Widget _muteButton() {
    return IconButton(
      onPressed: isConnected ? onMutePressed : null,
      tooltip: isMuted ? 'Unmute speaker' : 'Mute speaker',
      icon: Icon(
        isMuted ? Icons.volume_off_rounded : Icons.volume_up_rounded,
        size: 23,
      ),
      style: IconButton.styleFrom(
        fixedSize: const Size(42, 42),
        foregroundColor: Colors.white,
        disabledForegroundColor: Colors.white54,
        backgroundColor: isMuted
            ? const Color(0xFF7B2929)
            : Colors.white.withValues(alpha: .2),
        disabledBackgroundColor: Colors.white.withValues(alpha: .1),
      ),
    );
  }

  Widget _bluetoothButton() {
    return Tooltip(
      message: isScanning
          ? 'Scanning for PSoC6'
          : isConnected
              ? 'Connected. Tap to disconnect.'
              : 'Disconnected. Tap to scan.',
      child: Semantics(
        button: true,
        label: isScanning
            ? 'Scanning for PSoC6'
            : isConnected
                ? 'Bluetooth connected. Tap to disconnect.'
                : 'Bluetooth disconnected. Tap to scan.',
        child: Material(
          color: Colors.white.withValues(alpha: .2),
          shape: const CircleBorder(),
          child: InkWell(
            onTap: isScanning ? null : onBluetoothPressed,
            customBorder: const CircleBorder(),
            child: SizedBox(
              width: 42,
              height: 42,
              child: Center(
                child: isScanning
                    ? const SizedBox(
                        width: 20,
                        height: 20,
                        child: CircularProgressIndicator(
                          strokeWidth: 2,
                          color: Colors.white,
                        ),
                      )
                    : Icon(
                        isConnected
                            ? Icons.bluetooth_connected
                            : Icons.bluetooth_disabled_rounded,
                        color: Colors.white,
                        size: 23,
                      ),
              ),
            ),
          ),
        ),
      ),
    );
  }
}

class _ActionButton extends StatelessWidget {
  const _ActionButton({
    required this.label,
    required this.icon,
    required this.tooltip,
    required this.background,
    required this.onPressed,
  });

  final String label;
  final IconData icon;
  final String tooltip;
  final Color background;
  final VoidCallback? onPressed;

  @override
  Widget build(BuildContext context) {
    return SizedBox(
      height: 38,
      child: Tooltip(
        message: tooltip,
        child: OutlinedButton.icon(
          onPressed: onPressed,
          icon: Icon(icon, size: 17),
          label: Text(label, maxLines: 1, overflow: TextOverflow.fade, softWrap: false),
          style: OutlinedButton.styleFrom(
            foregroundColor: Colors.white,
            disabledForegroundColor: Colors.white54,
            side: BorderSide(color: Colors.white.withValues(alpha: .8)),
            backgroundColor: background,
            padding: const EdgeInsets.symmetric(horizontal: 6),
            textStyle: const TextStyle(
              fontSize: 11,
              fontWeight: FontWeight.w800,
              letterSpacing: .5,
            ),
          ),
        ),
      ),
    );
  }
}

/// One actuator: where it is, its estimated extension, and hold-to-move
/// buttons.
class _ActuatorRow extends StatelessWidget {
  const _ActuatorRow({
    required this.actuator,
    required this.place,
    required this.inches,
    required this.known,
    required this.homing,
    required this.motion,
    required this.enabled,
    required this.onStartMotion,
    required this.onStopMotion,
  });

  final String actuator;
  final String place;
  final double inches;
  final bool known;

  /// Flatten progress while this actuator is being homed, otherwise null.
  final String? homing;
  final String? motion;
  final bool enabled;
  final ValueChanged<String> onStartMotion;
  final VoidCallback onStopMotion;

  @override
  Widget build(BuildContext context) {
    final detail = homing != null
        ? 'Flattening, $homing'
        : '${inches.toStringAsFixed(2)} in${known ? '' : ' · position unknown'}';
    return Padding(
      padding: const EdgeInsets.only(bottom: 6),
      child: Container(
        padding: const EdgeInsets.symmetric(horizontal: 8, vertical: 4),
        decoration: BoxDecoration(
          color: Colors.white.withValues(alpha: .12),
          borderRadius: BorderRadius.circular(14),
        ),
        child: Row(
          children: [
            _ActuatorMarker(label: actuator, motion: motion),
            const SizedBox(width: 10),
            Expanded(
              child: Column(
                crossAxisAlignment: CrossAxisAlignment.start,
                children: [
                  Text(
                    place,
                    style: const TextStyle(
                      color: Colors.white,
                      fontWeight: FontWeight.w800,
                    ),
                  ),
                  Text(
                    detail,
                    maxLines: 1,
                    overflow: TextOverflow.ellipsis,
                    style: TextStyle(
                      color: known || homing != null
                          ? Colors.white70
                          : const Color(0xFFFFD0D0),
                      fontSize: 12,
                      fontWeight: FontWeight.w600,
                    ),
                  ),
                ],
              ),
            ),
            _HoldMotionButton(
              label: 'RET',
              icon: Icons.south_rounded,
              color: const Color(0xFF426E86),
              enabled: enabled,
              isActive: motion == 'retract',
              onStart: () => onStartMotion('retract'),
              onStop: onStopMotion,
            ),
            const SizedBox(width: 6),
            _HoldMotionButton(
              label: 'EXT',
              icon: Icons.north_rounded,
              color: _green,
              enabled: enabled,
              isActive: motion == 'extend',
              onStart: () => onStartMotion('extend'),
              onStop: onStopMotion,
            ),
          ],
        ),
      ),
    );
  }
}

class _ConnectionStatus extends StatelessWidget {
  const _ConnectionStatus({this.isConnected = false});

  final bool isConnected;

  @override
  Widget build(BuildContext context) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 12),
      decoration: BoxDecoration(
        color: Colors.white,
        borderRadius: BorderRadius.circular(16),
      ),
      child: Row(
        children: [
          Icon(
            Icons.bluetooth_rounded,
            color: isConnected ? _green : Colors.black45,
          ),
          SizedBox(width: 10),
          Expanded(
            child: Text(
              'PSoC 6',
              style: TextStyle(fontWeight: FontWeight.w600, color: _ink),
            ),
          ),
          _StatusPill(
            label: isConnected ? 'Connected' : 'Disconnected',
            color: isConnected ? _green : Color(0xFF777F7A),
          ),
        ],
      ),
    );
  }
}

class _GameLockPill extends StatelessWidget {
  const _GameLockPill({
    required this.isConnected,
    required this.gameState,
  });

  final bool isConnected;
  final ActuatorGameState gameState;

  @override
  Widget build(BuildContext context) {
    final isUnlocked = isConnected &&
        gameState == ActuatorGameState.waitingToStart;
    final color = isUnlocked ? const Color(0xFF174D35) : const Color(0xFF7B2929);

    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 14, vertical: 9),
      decoration: BoxDecoration(
        color: Colors.white.withValues(alpha: .94),
        borderRadius: BorderRadius.circular(999),
        boxShadow: const [
          BoxShadow(
            color: Color(0x22000000),
            blurRadius: 8,
            offset: Offset(0, 3),
          ),
        ],
      ),
      child: Row(
        mainAxisAlignment: MainAxisAlignment.center,
        children: [
          Icon(
            isUnlocked ? Icons.lock_open_rounded : Icons.lock_rounded,
            color: color,
            size: 17,
          ),
          const SizedBox(width: 7),
          Text(
            isUnlocked ? 'UNLOCKED' : 'LOCKED',
            style: TextStyle(
              color: color,
              fontSize: 12,
              fontWeight: FontWeight.w900,
              letterSpacing: .8,
            ),
          ),
        ],
      ),
    );
  }
}

class _ActuatorMarker extends StatelessWidget {
  const _ActuatorMarker({required this.label, this.motion});

  final String label;
  final String? motion;

  @override
  Widget build(BuildContext context) {
    return Container(
      width: 45,
      height: 45,
      alignment: Alignment.center,
      decoration: BoxDecoration(
        shape: BoxShape.circle,
        color: Colors.white,
        border: Border.all(
          color: motion == null ? const Color(0xFFDAE9DD) : const Color(0xFFFFD166),
          width: 3,
        ),
        boxShadow: const [
          BoxShadow(color: Color(0x26000000), blurRadius: 8, offset: Offset(0, 3)),
        ],
      ),
      child: Text(
        label,
        style: const TextStyle(
          color: _ink,
          fontSize: 14,
          fontWeight: FontWeight.w800,
        ),
      ),
    );
  }
}

class _HoldMotionButton extends StatelessWidget {
  const _HoldMotionButton({
    required this.label,
    required this.icon,
    required this.color,
    required this.enabled,
    required this.isActive,
    required this.onStart,
    required this.onStop,
  });

  final String label;
  final IconData icon;
  final Color color;
  final bool enabled;
  final bool isActive;
  final VoidCallback onStart;
  final VoidCallback onStop;

  @override
  Widget build(BuildContext context) {
    return GestureDetector(
      behavior: HitTestBehavior.opaque,
      onTapDown: enabled ? (_) => onStart() : null,
      onTapUp: enabled ? (_) => onStop() : null,
      onTapCancel: enabled ? onStop : null,
      child: AnimatedContainer(
        duration: const Duration(milliseconds: 120),
        width: 46,
        height: 44,
        decoration: BoxDecoration(
          color: isActive
              ? color
              : Colors.white.withValues(alpha: enabled ? .92 : .55),
          borderRadius: BorderRadius.circular(12),
          border: Border.all(color: color.withValues(alpha: enabled ? .55 : .2)),
          boxShadow: const [
            BoxShadow(
              color: Color(0x22000000),
              blurRadius: 5,
              offset: Offset(0, 2),
            ),
          ],
        ),
        child: Column(
          mainAxisAlignment: MainAxisAlignment.center,
          children: [
            Icon(
              icon,
              size: 15,
              color: isActive ? Colors.white : color.withValues(alpha: enabled ? 1 : .4),
            ),
            Text(
              label,
              style: TextStyle(
                color: isActive ? Colors.white : color.withValues(alpha: enabled ? 1 : .4),
                fontSize: 9,
                height: 1,
                fontWeight: FontWeight.w800,
              ),
            ),
          ],
        ),
      ),
    );
  }
}

class _StatusPill extends StatelessWidget {
  const _StatusPill({required this.label, required this.color});

  final String label;
  final Color color;

  @override
  Widget build(BuildContext context) {
    return Container(
      padding: const EdgeInsets.symmetric(horizontal: 10, vertical: 6),
      decoration: BoxDecoration(
        color: color.withValues(alpha: .1),
        borderRadius: BorderRadius.circular(999),
      ),
      child: Text(
        label,
        style: TextStyle(color: color, fontSize: 12, fontWeight: FontWeight.w700),
      ),
    );
  }
}

class _BlePeerPicker extends StatelessWidget {
  const _BlePeerPicker({required this.peers});

  final List<ActuatorBlePeer> peers;

  @override
  Widget build(BuildContext context) {
    return SafeArea(
      child: Padding(
        padding: const EdgeInsets.fromLTRB(16, 0, 16, 16),
        child: Column(
          mainAxisSize: MainAxisSize.min,
          crossAxisAlignment: CrossAxisAlignment.start,
          children: [
            Text('Choose PSoC6', style: Theme.of(context).textTheme.titleLarge),
            const SizedBox(height: 8),
            ConstrainedBox(
              constraints: BoxConstraints(
                maxHeight: MediaQuery.sizeOf(context).height * .6,
              ),
              child: ListView.builder(
                shrinkWrap: true,
                itemCount: peers.length,
                itemBuilder: (context, index) {
                  final peer = peers[index];
                  return ListTile(
                    leading: const Icon(Icons.bluetooth_rounded),
                    title: Text(peer.name),
                    subtitle: Text(peer.id),
                    onTap: () => Navigator.of(context).pop(peer),
                  );
                },
              ),
            ),
          ],
        ),
      ),
    );
  }
}

class _StatsPage extends StatelessWidget {
  const _StatsPage({
    required this.actuatorMotion,
    required this.isConnected,
    required this.status,
    required this.onResetStatsPressed,
  });

  final Map<String, String?> actuatorMotion;
  final bool isConnected;
  final MainBoardStatus? status;
  final VoidCallback onResetStatsPressed;

  @override
  Widget build(BuildContext context) {
    return ListView(
      padding: const EdgeInsets.all(16),
      children: [
          _ConnectionStatus(isConnected: isConnected),
          const SizedBox(height: 18),
          _TelemetryCard(status: status),
          const SizedBox(height: 10),
          Align(
            alignment: Alignment.centerRight,
            child: OutlinedButton.icon(
              onPressed: isConnected && status?.stats != null
                  ? onResetStatsPressed
                  : null,
              icon: const Icon(Icons.delete_sweep_rounded, size: 18),
              label: const Text('Reset stats'),
              style: OutlinedButton.styleFrom(
                foregroundColor: const Color(0xFF7B2929),
                side: const BorderSide(color: Color(0x667B2929)),
              ),
            ),
          ),
          const SizedBox(height: 18),
          Text('Actuators', style: Theme.of(context).textTheme.titleLarge),
          const SizedBox(height: 10),
          for (final actuator in const ['A1', 'A2', 'A3'])
            _ActuatorStatCard(
              actuator: actuator,
              motion: actuatorMotion[actuator],
            ),
        ],
    );
  }
}

class _ActuatorStatCard extends StatelessWidget {
  const _ActuatorStatCard({required this.actuator, required this.motion});

  final String actuator;
  final String? motion;

  @override
  Widget build(BuildContext context) {
    final state = switch (motion) {
      'extend' => 'Extending',
      'retract' => 'Retracting',
      _ => 'Stopped',
    };

    return Container(
      margin: const EdgeInsets.only(bottom: 8),
      padding: const EdgeInsets.all(14),
      decoration: BoxDecoration(
        color: Colors.white,
        borderRadius: BorderRadius.circular(16),
      ),
      child: Row(
        children: [
          _ActuatorMarker(label: actuator, motion: motion),
          const SizedBox(width: 12),
          Expanded(
            child: Column(
              crossAxisAlignment: CrossAxisAlignment.start,
              children: [
                Text(
                  'Actuator $actuator',
                  style: const TextStyle(fontWeight: FontWeight.w700),
                ),
              ],
            ),
          ),
          _StatusPill(
            label: state,
            color: motion == null ? const Color(0xFF777F7A) : _green,
          ),
        ],
      ),
    );
  }
}

class _TelemetryCard extends StatelessWidget {
  const _TelemetryCard({required this.status});

  final MainBoardStatus? status;

  @override
  Widget build(BuildContext context) {
    final board = status;
    return Container(
      padding: const EdgeInsets.all(16),
      decoration: BoxDecoration(
        color: Colors.white,
        borderRadius: BorderRadius.circular(18),
      ),
      child: Column(
        crossAxisAlignment: CrossAxisAlignment.start,
        children: [
          Text('Board status', style: Theme.of(context).textTheme.titleMedium),
          const SizedBox(height: 6),
          Text(
            board == null
                ? 'Connect to ECE453 Main to read the current board status.'
                : 'Status updates from the PSoC 6 main board.',
            style: const TextStyle(color: Colors.black54),
          ),
          const SizedBox(height: 14),
          Row(
            children: [
              Expanded(child: _StatPlaceholder(
                label: 'SENSOR',
                value: board == null
                    ? '—'
                    : board.sensorReady
                        ? 'Ready'
                        : board.sensorConnected
                            ? 'Link'
                            : 'Off',
              )),
            ],
          ),
          const SizedBox(height: 18),
          Text('Putt stats', style: Theme.of(context).textTheme.titleMedium),
          const SizedBox(height: 10),
          Row(
            children: [
              Expanded(child: _StatPlaceholder(
                label: 'PUTTS',
                value: board?.stats?.putts.toString() ?? '—',
              )),
              Expanded(child: _StatPlaceholder(
                label: 'MAKES',
                value: board?.stats?.makes.toString() ?? '—',
              )),
              Expanded(child: _StatPlaceholder(
                label: 'MISSES',
                value: board?.stats?.misses.toString() ?? '—',
              )),
              Expanded(child: _StatPlaceholder(
                label: 'MAKE %',
                value: board?.stats?.makePercent == null
                    ? '—'
                    : '${board!.stats!.makePercent}%',
              )),
            ],
          ),
          if (board != null) ...[
            const SizedBox(height: 12),
            Text(
              board.dispensePending
                  ? 'Ball dispense pending'
                  : 'No ball dispense pending',
              style: const TextStyle(color: Colors.black54),
            ),
          ],
        ],
      ),
    );
  }
}
class _StatPlaceholder extends StatelessWidget {
  const _StatPlaceholder({required this.label, required this.value});

  final String label;
  final String value;

  @override
  Widget build(BuildContext context) {
    return Column(
      crossAxisAlignment: CrossAxisAlignment.start,
      children: [
        Text(
          label,
          style: const TextStyle(
            color: Colors.black45,
            fontSize: 10,
            fontWeight: FontWeight.w700,
            letterSpacing: .7,
          ),
        ),
        const SizedBox(height: 4),
        Text(
          value,
          style: const TextStyle(
            color: _ink,
            fontSize: 18,
            fontWeight: FontWeight.w700,
          ),
        ),
      ],
    );
  }
}

/// A flatten was stopped before it finished.
class _FlattenStopped implements Exception {
  const _FlattenStopped();
}
