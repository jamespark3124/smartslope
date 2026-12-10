import 'package:actuator_controller/ble/actuator_ble_service.dart';
import 'package:flutter_test/flutter_test.dart';

MainBoardStatus _parse(int flags) =>
    MainBoardStatus.tryParse([1, flags, ...List.filled(14, 0)])!;

void main() {
  test('decodes mute and the latest putt result from the flags', () {
    expect(_parse(0x00).muted, isFalse);
    expect(_parse(0x00).lastResult, isNull);
    expect(_parse(0x20).muted, isTrue);
    expect(_parse(0x40).lastResult, PuttResult.made);
    expect(_parse(0x80).lastResult, PuttResult.missed);
    expect(_parse(0xC0).lastResult, isNull);
  });

  test('new flags do not disturb the existing ones', () {
    final status = _parse(0x40 | 0x20 | 0x08);
    expect(status.actuatorsLocked, isTrue);
    expect(status.sensorConnected, isFalse);
    expect(status.stats, isNull);
  });
}
