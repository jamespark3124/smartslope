import 'package:actuator_controller/green/green_estimate.dart';
import 'package:flutter_test/flutter_test.dart';

void main() {
  final t0 = DateTime(2026, 12, 8);
  DateTime at(double seconds) =>
      t0.add(Duration(microseconds: (seconds * 1e6).round()));

  test('timings follow the board: 6.25 s stroke at 80%, 6.875 s limit', () {
    expect(ActuatorTiming.extendStrokeSeconds, closeTo(6.25, 1e-9));
    expect(ActuatorTiming.boardLimitSeconds, closeTo(6.875, 1e-9));
  });

  test('the soft-start ramp loses 0.15 s; the board limit caps a press', () {
    expect(effectiveDriveSeconds(1), closeTo(.85, 1e-9));
    expect(effectiveDriveSeconds(.15), closeTo(.0375, 1e-9));
    expect(effectiveDriveSeconds(20), closeTo(6.875 - .15, 1e-9));
  });

  test('homing covers the stroke plus the buffer, each press under the limit', () {
    final presses = homingPresses();
    final seconds = presses.map((p) => p.inMicroseconds / 1e6).toList();
    expect(seconds, hasLength(2));
    expect(seconds[0], closeTo(6.625, 1e-6));
    for (final s in seconds) {
      expect(s, lessThan(ActuatorTiming.boardLimitSeconds));
    }
    final driven = seconds.map(effectiveDriveSeconds).reduce((a, b) => a + b);
    expect(driven, closeTo(6.25 * 1.25, 1e-6));
  });

  test('a hold moves the estimate by time, within 0-2 in', () {
    final green = GreenEstimate();
    green.start('A1', 'extend', t0);
    // Half the stroke's drive time, plus the ramp loss.
    expect(green.at('A1', at(3.125 + .15)), closeTo(1, 1e-9));
    green.stop('A1', at(3.125 + .15));
    expect(green.settled('A1'), closeTo(1, 1e-9));
    green.start('A1', 'retract', at(10));
    green.stop('A1', at(19));
    expect(green.settled('A1'), 0);
    green.start('A1', 'extend', at(20));
    expect(green.at('A1', at(40)), 2);
  });

  test('a move whose start was not delivered is undone', () {
    final green = GreenEstimate(inches: {'A2': .5});
    final id = green.start('A2', 'extend', t0);
    green.stop('A2', at(2));
    green.discard('A2', id);
    expect(green.settled('A2'), .5);
  });

  test('positions are unknown until homed', () {
    final green = GreenEstimate(inches: {'A3': 1.2});
    expect(green.allKnown, isFalse);
    for (final a in GreenEstimate.actuators) {
      green.setHomed(a);
    }
    expect(green.allKnown, isTrue);
    expect(green.settled('A3'), 0);
    green.setUnknown('A3');
    expect(green.isKnown('A3'), isFalse);
  });

  test('the page gets heights in its own order: A3, A2, A1', () {
    final snapshot = GreenSnapshot(const {'A1': 1, 'A2': .5, 'A3': .25}, const {'A1'});
    expect(snapshot.toJson(),
        '{"h":[0.2500,0.5000,1.0000],"known":[false,false,true]}');
  });
}
