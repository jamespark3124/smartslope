/// Open-loop estimate of how far each actuator is extended.
///
/// Nothing on the green measures position: the main board only starts, stops
/// and brakes the actuators. The app estimates each one from how long it has
/// been driven, using the timings below. Retracting all the way (see
/// [homingPresses]) is the only way to get back to a known position.
library;

/// Actuator timings. Edit these after timing a full stroke on the real green.
abstract final class ActuatorTiming {
  /// Full stroke, in inches (the simulator's 0-2 in range).
  static const strokeInches = 2.0;

  /// Full retraction to full extension with no PWM (100% duty), in seconds.
  static const fullDutyStrokeSeconds = 5.0;

  /// Main-board PWM duty (ACTUATOR_DEFAULT_DUTY in task_actuator_control.h).
  static const dutyPercent = 80;

  /// Full stroke at [dutyPercent], assuming speed scales with duty:
  /// 5 s * 100 / 80 = 6.25 s. Replace with measured times if they differ;
  /// extending lifts the green, so the two directions may not match.
  static const extendStrokeSeconds = fullDutyStrokeSeconds * 100 / dutyPercent;
  static const retractStrokeSeconds = fullDutyStrokeSeconds * 100 / dutyPercent;

  /// The board ramps duty up linearly over this time at the start of every
  /// move (ACTUATOR_PWM_RAMP_MS), losing half of it in travel.
  static const rampSeconds = 0.3;

  /// The board stops any move after this long (ACTUATOR_TRAVEL_MS * 100 /
  /// duty): 5.5 s * 100 / 80 = 6.875 s.
  static const boardLimitSeconds = 5.5 * 100 / dutyPercent;

  /// Extra retraction time when homing, for actuators slower than the
  /// estimate (motors under load usually run slower than duty alone predicts).
  static const homingBuffer = .25;

  /// Homing presses end this long before the board's own limit, so the app's
  /// stop, not the board's timeout, ends them.
  static const homingPressMargin = .25;

  /// Pause after each homing press, before the next press or actuator, so only
  /// one motor ever runs and the supply recovers between moves.
  static const homingPause = Duration(milliseconds: 600);
}

/// Seconds of full-speed travel in a press held for [held] seconds: the board
/// stops it at its limit, and the soft-start ramp loses half its length.
double effectiveDriveSeconds(double held) {
  const ramp = ActuatorTiming.rampSeconds;
  final t = held.clamp(0.0, ActuatorTiming.boardLimitSeconds);
  return t < ramp ? t * t / (2 * ramp) : t - ramp / 2;
}

/// How long to hold retract, press by press, to bring a fully extended
/// actuator to its end stop with [ActuatorTiming.homingBuffer] to spare.
/// No press reaches the board's limit, so each is ended by the app.
List<Duration> homingPresses() {
  const maxPress =
      ActuatorTiming.boardLimitSeconds - ActuatorTiming.homingPressMargin;
  var needed =
      ActuatorTiming.retractStrokeSeconds * (1 + ActuatorTiming.homingBuffer);
  final presses = <Duration>[];
  while (needed > 1e-6) {
    // At least one ramp long, so a short last press still moves.
    final press = (needed + ActuatorTiming.rampSeconds / 2)
        .clamp(ActuatorTiming.rampSeconds, maxPress);
    presses.add(Duration(microseconds: (press * 1e6).round()));
    needed -= effectiveDriveSeconds(press);
  }
  return presses;
}

class _Move {
  _Move(this.id, this.direction, this.start, this.before);
  final int id;
  final String direction;
  final DateTime start;
  final double before;
}

/// Estimated extension of A1-A3, in inches from fully retracted.
class GreenEstimate {
  GreenEstimate({Map<String, double>? inches, Set<String>? known})
      : _inches = {for (final a in actuators) a: inches?[a] ?? 0},
        _known = {...?known};

  static const actuators = ['A1', 'A2', 'A3'];

  final Map<String, double> _inches;
  final Set<String> _known;
  final Map<String, _Move> _moves = {};
  final Map<String, _Move> _lastMove = {};
  int _nextId = 0;

  /// False until the actuator has been homed. A guess is still kept.
  bool isKnown(String actuator) => _known.contains(actuator);
  bool get allKnown => actuators.every(_known.contains);
  bool get isMoving => _moves.isNotEmpty;

  /// The settled estimate, ignoring any move in progress.
  double settled(String actuator) => _inches[actuator]!;

  /// The estimate at [now], including a move in progress.
  double at(String actuator, DateTime now) {
    final move = _moves[actuator];
    return move == null ? _inches[actuator]! : _apply(move, now);
  }

  /// A move began at [now]. Returns its id, for [discard].
  int start(String actuator, String direction, DateTime now) {
    final existing = _moves[actuator];
    if (existing != null) return existing.id;
    final move = _Move(_nextId++, direction, now, _inches[actuator]!);
    _moves[actuator] = move;
    _lastMove[actuator] = move;
    return move.id;
  }

  /// The move ended at [now]. Does nothing if none was in progress.
  void stop(String actuator, DateTime now) {
    final move = _moves.remove(actuator);
    if (move != null) _inches[actuator] = _apply(move, now);
  }

  /// Move [id] never happened (its start was not delivered): forget it, even
  /// if it was already stopped.
  void discard(String actuator, int id) {
    final last = _lastMove[actuator];
    if (last == null || last.id != id) return;
    _moves.remove(actuator);
    _inches[actuator] = last.before;
  }

  /// The actuator was retracted to its end stop.
  void setHomed(String actuator) {
    _moves.remove(actuator);
    _inches[actuator] = 0;
    _known.add(actuator);
  }

  /// A homing was cut short: keep the guess, but it can no longer be trusted.
  void setUnknown(String actuator) => _known.remove(actuator);

  double _apply(_Move move, DateTime now) {
    final held = now.difference(move.start).inMicroseconds / 1e6;
    final extend = move.direction == 'extend';
    final strokeSeconds = extend
        ? ActuatorTiming.extendStrokeSeconds
        : ActuatorTiming.retractStrokeSeconds;
    final inches = effectiveDriveSeconds(held) /
        strokeSeconds *
        ActuatorTiming.strokeInches;
    return (move.before + (extend ? inches : -inches))
        .clamp(0.0, ActuatorTiming.strokeInches);
  }
}

/// What the green page shows: one estimate per actuator.
class GreenSnapshot {
  const GreenSnapshot(this.inches, this.known);

  GreenSnapshot.of(GreenEstimate estimate, DateTime now)
      : inches = {
          for (final a in GreenEstimate.actuators) a: estimate.at(a, now)
        },
        known = {
          for (final a in GreenEstimate.actuators)
            if (estimate.isKnown(a)) a
        };

  final Map<String, double> inches;
  final Set<String> known;

  /// The page's actuator order: A (left), B (upper right), C (lower right).
  static const pageOrder = ['A3', 'A2', 'A1'];

  /// JSON for the page's setGreen(): heights and whether each is known.
  String toJson() =>
      '{"h":[${pageOrder.map((a) => (inches[a] ?? 0).toStringAsFixed(4)).join(',')}],'
      '"known":[${pageOrder.map((a) => known.contains(a)).join(',')}]}';

  @override
  bool operator ==(Object other) =>
      other is GreenSnapshot &&
      GreenEstimate.actuators.every((a) =>
          (inches[a] ?? 0) == (other.inches[a] ?? 0) &&
          known.contains(a) == other.known.contains(a));

  @override
  int get hashCode => Object.hashAll(GreenEstimate.actuators
      .map((a) => Object.hash(inches[a], known.contains(a))));
}
