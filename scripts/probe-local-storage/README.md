# Local storage check

This standalone Xcode project checks two ordinary app operations. It asks whether the system can evaluate the device owner policy, then tests a local Keychain marker in the app's own sandbox. The second trial provides a fresh LAContext. Neither trial authenticates a user. A successful check gives no information about the account password, the Apple sign-in service or iCloud sync.

Each trial uses a unique random item name and a fixed nonsecret value. Only a successful insertion permits a read and deletion of that exact item. The app offers no account entry field, imports no credentials, requests no shared Keychain group, and makes no network request. Only the simulator build accepts the test launch argument and writes a status file.

## Build and test

Run this on a Mac with Xcode and an available iPhone simulator.

```sh
python3 scripts/probe-local-storage/check.py
```

The command runs six host checks with injected results, compiles the iPhoneOS target, builds the simulator target and runs both marker trials in a new simulator. The simulator is removed when the run finishes. A simulator without a passcode can report an unavailable device owner policy. The marker results are checked independently.

The existing manual package workflow has a local_check input on this branch. Selecting it runs only this test on macOS. This mode needs no board configuration, installation seed, signing identity or IPSW. It produces no installable phone image.

## Device test

Open LocalCheck.xcodeproj in Xcode. Use Apple's standard development signing with an eligible test device. Choose a unique bundle identifier for the development team if needed. With the device unlocked, run the app and tap the blue button once. The on-screen results cover capability, insert, read, comparison and cleanup. Record only the numeric codes and operation names. Keep all credentials and device identifiers private.

Missing signing support or a status such as -34018 requires checking the development environment before interpreting storage results. If a cleanup fails, stop the test. Do not clear a system Keychain to remove an app marker.

The app uses the public [LocalAuthentication](https://developer.apple.com/documentation/localauthentication/lacontext) and [Keychain Services](https://developer.apple.com/documentation/security/keychain-services) APIs.
