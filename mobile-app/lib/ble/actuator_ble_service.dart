import 'dart:async';

import 'package:flutter/foundation.dart';
import 'package:flutter_blue_plus/flutter_blue_plus.dart';

/// Main-board phone GATT contract currently implemented by the firmware.
abstract final class ActuatorBleProtocol {
  static const serviceUuid = '55e75452-e2e1-498a-b8c8-314b46610002';
  static const statusCharacteristicUuid =
      '55e75452-e2e1-498a-b8c8-314b46610003';
  static const commandCharacteristicUuid =
      '55e75452-e2e1-498a-b8c8-314b46610004';

  static const protocolVersion = 1;
  static const startExtend = 1;
  static const startRetract = 2;
  static const stop = 3;
  static const resetGame = 4;
  static const puttMissed = 5;
  static const resetStats = 6;
  static const puttEnded = 7;
  static const setMute = 8;
  static const actuatorIds = {'A1': 1, 'A2': 2, 'A3': 3};
}

enum ActuatorGameState { unknown, waitingToStart, inProgress }

/// How the main board scored a putt.
enum PuttResult { made, missed }

/// Make/miss totals the main board keeps in its EEPROM.
@immutable
class PuttStats {
  const PuttStats({required this.makes, required this.misses});

  final int makes;
  final int misses;

  int get putts => makes + misses;

  /// Whole-number make percentage, or null before the first putt.
  int? get makePercent => putts == 0 ? null : (makes * 100 / putts).round();
}

@immutable
class MainBoardStatus {
  const MainBoardStatus({
    required this.sensorConnected,
    required this.sensorReady,
    required this.dispensePending,
    required this.actuatorsLocked,
    required this.muted,
    required this.lastResult,
    required this.stats,
  });

  final bool sensorConnected;
  final bool sensorReady;
  final bool dispensePending;
  final bool actuatorsLocked;

  /// The speaker is muted.
  final bool muted;

  /// Result of the latest putt; null while it is unscored or if it was reset.
  final PuttResult? lastResult;

  /// Null until the board has loaded its totals, or on older firmware that
  /// still sends the 8-byte status.
  final PuttStats? stats;

  /// Bytes: version, flags, motion sequence LE16, motion count LE32, then
  /// makes LE32 and misses LE32 (16 bytes). Older firmware sends only the
  /// first 8, which still parses without stats.
  static MainBoardStatus? tryParse(List<int> value) {
    if ((value.length != 8 && value.length != 16) || value[0] != 1) {
      return null;
    }
    final flags = value[1];
    final hasStats = value.length == 16 && (flags & 0x10) != 0;
    return MainBoardStatus(
      sensorConnected: (flags & 0x01) != 0,
      sensorReady: (flags & 0x02) != 0,
      dispensePending: (flags & 0x04) != 0,
      actuatorsLocked: (flags & 0x08) != 0,
      muted: (flags & 0x20) != 0,
      lastResult: switch (flags >> 6) {
        1 => PuttResult.made,
        2 => PuttResult.missed,
        _ => null,
      },
      stats: hasStats
          ? PuttStats(makes: _u32(value, 8), misses: _u32(value, 12))
          : null,
    );
  }

  static int _u32(List<int> value, int offset) =>
      value[offset] |
      (value[offset + 1] << 8) |
      (value[offset + 2] << 16) |
      (value[offset + 3] << 24);
}

class ActuatorBlePeer {
  const ActuatorBlePeer({
    required this.name,
    required this.id,
    required BluetoothDevice device,
  }) : _device = device;

  final String name;
  final String id;
  final BluetoothDevice _device;
}

/// Discovers the main board, polls status, and sends hold-to-move commands.
class ActuatorBleService extends ChangeNotifier {
  BluetoothDevice? _device;
  BluetoothCharacteristic? _statusCharacteristic;
  BluetoothCharacteristic? _commandCharacteristic;
  StreamSubscription<BluetoothConnectionState>? _connectionSubscription;
  Timer? _statusPoll;
  Future<void> _writeTail = Future<void>.value();
  bool _isScanning = false;
  bool _isConnected = false;
  bool _isPolling = false;
  MainBoardStatus? _status;

  /// When a new [MainBoardStatus.lastResult] was first seen on this connection.
  DateTime? _resultSeenAt;

  bool get isScanning => _isScanning;
  bool get isConnected => _isConnected;
  MainBoardStatus? get status => _status;
  ActuatorGameState get gameState {
    final current = _status;
    if (!_isConnected || current == null) return ActuatorGameState.unknown;
    return current.actuatorsLocked
        ? ActuatorGameState.inProgress
        : ActuatorGameState.waitingToStart;
  }

  bool get canMoveActuators =>
      _isConnected && gameState == ActuatorGameState.waitingToStart;

  Future<List<ActuatorBlePeer>> scan({
    Duration timeout = const Duration(seconds: 8),
  }) async {
    if (_isScanning) return const [];
    _isScanning = true;
    notifyListeners();
    try {
      if (!await FlutterBluePlus.isSupported) {
        throw StateError('Bluetooth LE is not available on this device.');
      }

      await FlutterBluePlus.startScan(
        withServices: [Guid(ActuatorBleProtocol.serviceUuid)],
        timeout: timeout,
      );
      await FlutterBluePlus.isScanning
          .where((scanning) => !scanning)
          .first
          .timeout(timeout + const Duration(seconds: 2));

      final peersById = <String, ActuatorBlePeer>{};
      for (final result in FlutterBluePlus.lastScanResults) {
        final device = result.device;
        final id = device.remoteId.toString();
        final advertisedName = result.advertisementData.advName;
        final name = advertisedName.isNotEmpty
            ? advertisedName
            : (device.platformName.isNotEmpty
                ? device.platformName
                : 'PSoC 6');
        peersById[id] = ActuatorBlePeer(name: name, id: id, device: device);
      }
      final peers = peersById.values.toList()
        ..sort((a, b) => a.name.toLowerCase().compareTo(b.name.toLowerCase()));
      return peers;
    } finally {
      _isScanning = false;
      notifyListeners();
    }
  }

  Future<void> connect(ActuatorBlePeer peer) async {
    await disconnect();
    final device = peer._device;
    _device = device;
    _connectionSubscription = device.connectionState.listen((state) {
      if (state == BluetoothConnectionState.disconnected &&
          identical(_device, device)) {
        _statusPoll?.cancel();
        _statusPoll = null;
        _device = null;
        _statusCharacteristic = null;
        _commandCharacteristic = null;
        _isConnected = false;
        _status = null;
        notifyListeners();
      }
    });

    try {
      await device.connect(
        license: License.nonprofit,
        timeout: const Duration(seconds: 15),
      );
      final services = await device.discoverServices();
      BluetoothCharacteristic? statusCharacteristic;
      BluetoothCharacteristic? commandCharacteristic;
      for (final service in services) {
        if (service.uuid != Guid(ActuatorBleProtocol.serviceUuid)) continue;
        for (final characteristic in service.characteristics) {
          if (characteristic.uuid ==
                  Guid(ActuatorBleProtocol.statusCharacteristicUuid) &&
              characteristic.properties.read) {
            statusCharacteristic = characteristic;
          } else if (characteristic.uuid ==
                  Guid(ActuatorBleProtocol.commandCharacteristicUuid) &&
              characteristic.properties.write) {
            commandCharacteristic = characteristic;
          }
        }
      }
      if (statusCharacteristic == null) {
        throw StateError(
          'The main-board status characteristic was not found or is not readable.',
        );
      }
      if (commandCharacteristic == null) {
        throw StateError(
          'The main-board command characteristic was not found or is not writable.',
        );
      }

      _statusCharacteristic = statusCharacteristic;
      _commandCharacteristic = commandCharacteristic;
      _isConnected = true;
      await _readStatus();
      _statusPoll = Timer.periodic(
        const Duration(milliseconds: 250),
        (timer) => unawaited(_pollStatus(timer.tick)),
      );
      notifyListeners();
    } catch (_) {
      await disconnect();
      rethrow;
    }
  }

  Future<void> startExtend(String actuator) =>
      _sendActuatorCommand(ActuatorBleProtocol.startExtend, actuator);

  Future<void> startRetract(String actuator) =>
      _sendActuatorCommand(ActuatorBleProtocol.startRetract, actuator);

  Future<void> stop(String actuator) =>
      _sendActuatorCommand(ActuatorBleProtocol.stop, actuator);

  Future<void> resetGame() => _sendPacket([
        ActuatorBleProtocol.protocolVersion,
        ActuatorBleProtocol.resetGame,
        0,
      ]);

  /// Scores a miss from the MISS button, whatever the load cell says. The board
  /// counts the miss in its EEPROM, ends the putt and releases the dispenser.
  /// It rejects the write unless a putt is in play and not yet scored.
  Future<void> markMiss() async {
    // The polled state can be a second old, so check again before giving up.
    if (gameState != ActuatorGameState.inProgress) await _readStatus();
    if (gameState != ActuatorGameState.inProgress) {
      throw StateError('No putt is in progress.');
    }
    await _sendPacket([
      ActuatorBleProtocol.protocolVersion,
      ActuatorBleProtocol.puttMissed,
      0,
    ]);
    // Pick up the new totals now instead of on the next one-second poll.
    await _readStatus();
  }

  /// Tells the main board that the camera saw the putt end, then waits for the
  /// load cell's verdict. Returns null if the putt was reset or no result came.
  Future<PuttResult?> reportPuttEnded() async {
    await _readStatus();
    // The board scores a make as soon as the ball is in the cup, so the result
    // is usually already in.
    if (_justScored) return _status?.lastResult;
    if (gameState != ActuatorGameState.inProgress) {
      throw StateError('No putt is in progress.');
    }
    try {
      await _sendPacket([
        ActuatorBleProtocol.protocolVersion,
        ActuatorBleProtocol.puttEnded,
        0,
      ]);
    } catch (_) {
      await _readStatus();
      if (_justScored) return _status?.lastResult;
      rethrow;
    }
    final deadline = DateTime.now().add(const Duration(seconds: 6));
    while (_isConnected && DateTime.now().isBefore(deadline)) {
      await Future<void>.delayed(const Duration(milliseconds: 100));
      await _readStatus();
      final result = _status?.lastResult;
      if (result != null) return result;
      if (gameState != ActuatorGameState.inProgress) return null;
    }
    return null;
  }

  bool get _justScored {
    final seenAt = _resultSeenAt;
    return _status?.lastResult != null &&
        seenAt != null &&
        DateTime.now().difference(seenAt) < const Duration(seconds: 6);
  }

  /// Mutes or unmutes the main board's speaker. The board forgets this when it
  /// is reset.
  Future<void> setMuted(bool muted) async {
    await _sendPacket([
      ActuatorBleProtocol.protocolVersion,
      ActuatorBleProtocol.setMute,
      muted ? 1 : 0,
    ]);
    await _readStatus();
  }

  /// Zeroes the make/miss totals in the main board's EEPROM. The game state
  /// is left alone.
  Future<void> resetStats() async {
    await _sendPacket([
      ActuatorBleProtocol.protocolVersion,
      ActuatorBleProtocol.resetStats,
      0,
    ]);
    // The board clears the EEPROM on its own task, so give the write a moment
    // before reading the totals back.
    await Future<void>.delayed(const Duration(milliseconds: 200));
    await _readStatus();
  }

  Future<void> _sendActuatorCommand(int opcode, String actuator) {
    final actuatorId = ActuatorBleProtocol.actuatorIds[actuator];
    if (actuatorId == null) {
      return Future.error(ArgumentError.value(actuator, 'actuator'));
    }
    if ((opcode == ActuatorBleProtocol.startExtend ||
            opcode == ActuatorBleProtocol.startRetract) &&
        !canMoveActuators) {
      return Future.error(StateError('Actuators are locked by the game state.'));
    }
    return _sendPacket([
      ActuatorBleProtocol.protocolVersion,
      opcode,
      actuatorId,
    ]);
  }

  Future<void> _sendPacket(List<int> packet) {
    final characteristic = _commandCharacteristic;
    if (!_isConnected || characteristic == null) {
      return Future.error(StateError('Connect to the PSoC 6 first.'));
    }
    final nextWrite = _writeTail.then<void>(
      (_) => characteristic.write(packet, withoutResponse: false),
      onError: (Object _, StackTrace __) =>
          characteristic.write(packet, withoutResponse: false),
    );
    _writeTail = nextWrite;
    return nextWrite;
  }

  /// Polls four times a second during a putt, so its result shows promptly, and
  /// once a second otherwise.
  Future<void> _pollStatus(int tick) async {
    if (_isPolling) return;
    if (gameState != ActuatorGameState.inProgress && tick % 4 != 0) return;
    _isPolling = true;
    try {
      await _readStatus();
    } finally {
      _isPolling = false;
    }
  }

  Future<void> _readStatus() async {
    final characteristic = _statusCharacteristic;
    if (!_isConnected || characteristic == null) return;
    try {
      final parsed = MainBoardStatus.tryParse(await characteristic.read());
      if (parsed == null) {
        throw StateError('Unexpected PSoC 6 status packet (expected 8 or 16 bytes, v1).');
      }
      final previous = _status;
      if (parsed.lastResult == null) {
        _resultSeenAt = null;
      } else if (previous != null && previous.lastResult == null) {
        _resultSeenAt = DateTime.now();
      }
      _status = parsed;
      notifyListeners();
    } catch (error) {
      debugPrint('Could not read PSoC 6 status: $error');
    }
  }

  Future<void> disconnect() async {
    final device = _device;
    _device = null;
    _statusCharacteristic = null;
    _commandCharacteristic = null;
    _isConnected = false;
    _status = null;
    _statusPoll?.cancel();
    _statusPoll = null;
    await _connectionSubscription?.cancel();
    _connectionSubscription = null;
    notifyListeners();
    if (device != null && device.isConnected) await device.disconnect();
  }

  @override
  void dispose() {
    final device = _device;
    _device = null;
    _statusCharacteristic = null;
    _commandCharacteristic = null;
    _isConnected = false;
    _statusPoll?.cancel();
    _statusPoll = null;
    unawaited(_connectionSubscription?.cancel());
    _connectionSubscription = null;
    if (device != null && device.isConnected) unawaited(device.disconnect());
    super.dispose();
  }
}
