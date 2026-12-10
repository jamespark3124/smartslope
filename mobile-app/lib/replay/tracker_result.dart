import 'package:actuator_controller/ble/actuator_ble_service.dart';

/// The name assets/tracker/index.html uses for [result] in boardResult().
String trackerResult(PuttResult? result) => switch (result) {
      PuttResult.made => 'made',
      PuttResult.missed => 'miss',
      null => 'unknown',
    };
