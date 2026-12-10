# Install the Flutter app on an iPhone from a Mac

This installs the app directly onto your iPhone for development. It does not publish the app to the App Store. A free Apple Account is enough for personal testing; its development app profile must be renewed periodically.

## Before the visit

Bring:

- Your iPhone and its passcode.
- A USB cable that supports data, not just charging.
- Your Apple Account login. Use your own account in Xcode; your friend does not need to share their Apple password.
- The PSoC6 only if you also want to test BLE. The app can be installed without it.

Get the latest `mobile_app` folder onto the Mac. You can push the project to Git and clone/pull it there, or copy the `mobile_app` folder with a USB drive or AirDrop. On the Mac, open a Terminal window.

## 1. Install Xcode

1. Install Xcode from the Mac App Store. This is a large download and may take a while.
2. Open Xcode once and let it install any additional components it requests.
3. In Terminal, select this Xcode installation and finish first-run setup:

   ```sh
   sudo xcode-select -s /Applications/Xcode.app/Contents/Developer
   sudo xcodebuild -runFirstLaunch
   sudo xcodebuild -license
   ```

   Read and accept the license when prompted. If Xcode is installed somewhere other than `/Applications/Xcode.app`, use its actual path in the first command.

4. Download iOS platform support:

   ```sh
   xcodebuild -downloadPlatform iOS
   ```

   This may take some time. If Xcode reports iOS platform support is already installed, continue.

## 2. Install Flutter

VS Code is optional; Flutter and Xcode are what build the app. If your friend already has Flutter installed, skip to step 3 and verify it with `flutter --version`.

One command-line installation option is to clone Flutter's stable SDK into your home directory:

```sh
mkdir -p "$HOME/development"
git clone https://github.com/flutter/flutter.git --branch stable --depth 1 "$HOME/development/flutter"
echo 'export PATH="$HOME/development/flutter/bin:$PATH"' >> "$HOME/.zprofile"
source "$HOME/.zprofile"
flutter --version
```

If `git` is not found, install Xcode's command-line tools with:

```sh
xcode-select --install
```

Follow the installer prompt, then rerun the Flutter installation commands. Alternatively, download and extract the macOS Flutter SDK from [Flutter's installation page](https://docs.flutter.dev/install), then add its `bin` directory to `PATH` as shown above.

If your friend uses VS Code, they can install the **Flutter** extension from Extensions; it also installs the Dart extension. They can use **Command Palette → Flutter: New Project** or **Flutter: Change SDK** to choose/download Flutter. VS Code is not required for the Xcode signing steps.

## 3. Install CocoaPods and check the tools

Flutter's iOS BLE plugin needs the native iOS plugin dependencies. Check whether CocoaPods is already installed:

```sh
pod --version
```

If that says `command not found` and Homebrew is installed, install CocoaPods:

```sh
brew install cocoapods
```

If Homebrew is not installed, install it using the instructions at [brew.sh](https://brew.sh/), open a new Terminal window, and run `brew install cocoapods`.

Check Xcode, Flutter, CocoaPods, and the connected-device toolchain:

```sh
xcodebuild -version
flutter doctor -v
```

Resolve any errors shown under **Xcode** in `flutter doctor -v` before proceeding. Warnings for platforms you are not using, such as Android, can be ignored for this iPhone setup.

## 4. Open the app project and generate iOS files

In Terminal, change into the `mobile_app` directory—the one containing this app's `pubspec.yaml`:

```sh
cd /path/to/sw/mobile_app
pwd
ls
```

Replace `/path/to/sw/mobile_app` with the actual location on the Mac. Make sure `ls` shows `pubspec.yaml` for `actuator_controller`. Do not run these commands from the parent `sw` folder.

If there is no `ios` directory yet, generate the iOS runner:

```sh
flutter create --platforms=ios .
```

Then fetch Flutter dependencies:

```sh
flutter pub get
```

If the project already has an `ios` directory, skip `flutter create --platforms=ios .` and run only `flutter pub get`.

## 5. Add the Bluetooth usage description

Open `ios/Runner/Info.plist` in VS Code or another text editor. Inside its top-level `<dict>`, add this entry once:

```xml
<key>NSBluetoothAlwaysUsageDescription</key>
<string>Connect to the PSoC 6 to control the putting-green actuators.</string>
```

Save the file. iOS requires this message before the app can use Bluetooth. The app requests permission when it first starts a BLE scan.

## 6. Set up app signing in Xcode

After `flutter pub get` finishes, open the generated workspace:

```sh
open ios/Runner.xcworkspace
```

In Xcode:

1. Select **Runner** in the project navigator, then select the **Runner** app target.
2. Open **Signing & Capabilities**.
3. Turn on **Automatically manage signing**.
4. In **Team**, add your Apple Account if necessary, then select your **Personal Team**.
5. If Xcode asks for a bundle identifier, use a unique identifier, such as `com.yourname.puttinggreen`.

If Xcode prompts you to sign into an Apple Account, sign in with yours. A paid Apple Developer Program membership is not required for this personal test install. Apple says free Personal Team provisioning profiles expire after 7 days, so you may need to rebuild and reinstall the app every week.

## 7. Connect the iPhone and launch the app

1. Unlock the iPhone and connect it to the Mac using the data-capable cable.
2. On the iPhone, tap **Trust This Computer** if prompted and enter its passcode. In Xcode, approve any prompt to use the device.
3. Enable Developer Mode on the iPhone: **Settings → Privacy & Security → Developer Mode**. Turn it on, restart the phone, then confirm **Turn On** after restart. If that setting is not visible, first connect and trust the phone, then reopen Xcode.
4. In Terminal, from `mobile_app`, list available devices:

   ```sh
   flutter devices
   ```

5. Run the app on the iPhone. Replace `<device_id>` with the ID shown by `flutter devices`:

   ```sh
   flutter run -d <device_id>
   ```

   Keep the Mac awake while the first build runs; it can take a few minutes. Later launches can use the same command. Alternatively, select the iPhone as Xcode's run destination and press **Run**.

6. Allow Bluetooth when iOS asks. If iOS shows an **Untrusted Developer** message, open **Settings → General → VPN & Device Management**, select the developer entry, and trust it.

## What to expect from BLE

The app can install and open without the PSoC6. To control actuators, the PSoC6 firmware must advertise the BLE service and writable characteristic described in `README.md`, then handle the app's extend, retract, and stop commands. That GATT service is not yet in the current firmware project, so phone installation alone does not mean actuator control is ready.

When the PSoC6 firmware is ready, keep the app open in the foreground, start advertising on the PSoC6, tap the Bluetooth icon, and select it from the scan list. Test one actuator at a time after firmware disconnect and timeout stop behavior is implemented.

## Official references

- [Flutter iOS setup](https://docs.flutter.dev/platform-integration/ios/setup)
- [Flutter SDK installation](https://docs.flutter.dev/install)
- [Apple Developer Mode setup](https://developer.apple.com/documentation/xcode/enabling-developer-mode-on-a-device/)
- [Apple Personal Team provisioning limits](https://developer.apple.com/help/account/basics/about-your-developer-account/)
- [FlutterBluePlus iOS Bluetooth setup](https://pub.dev/packages/flutter_blue_plus)
