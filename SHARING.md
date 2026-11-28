# Sharing Vectis Studio with another Mac

## 1. One-time setup (Apple Developer Program, $99/yr)
1. Enroll at https://developer.apple.com/programs/ (an individual account is fine).
2. In Xcode → Settings → Accounts → Manage Certificates → **+ → Developer ID Application**. (Or create it at developer.apple.com → Certificates.)
3. Find the exact identity name:
   `security find-identity -v -p codesigning`  → e.g. `Developer ID Application: Jim Robinson (ABCDE12345)`
4. Create an app-specific password at https://account.apple.com → Sign-In and Security → App-Specific Passwords, then store notary credentials once:
   ```
   xcrun notarytool store-credentials vectis --apple-id "you@example.com" --team-id ABCDE12345
   ```
   (it prompts for the app-specific password — type it there, nowhere else)

## 2. Build a trusted installer
```
SIGN_ID="Developer ID Application: Jim Robinson (ABCDE12345)" NOTARY_PROFILE=vectis ./package.sh
```
This signs everything with the hardened runtime, builds `dist/Vectis Studio.dmg`, sends it to Apple for notarization, staples the ticket, and runs a Gatekeeper check. Send that DMG; it opens with no warnings (even offline, because the ticket is stapled).

## 3. What the other person needs
- macOS 13 or newer, Apple Silicon (the build is arm64).
- NDI Tools is optional but recommended (NDI HX sources and Studio Monitor).
- Their own Meteomatics login for the weather panel (yours is not in the app — it lives in your ~/.vectis-studio folder).
- On first launch macOS asks for camera / microphone / local-network access.

## No paid account? (works, but with a warning)
Ad-hoc builds run fine on your Mac. On another Mac, Gatekeeper blocks them; the recipient can:
- right-click the app → **Open** → Open, or
- run `xattr -dr com.apple.quarantine /Applications/Vectis Studio.app`
(On macOS 15+, they may also need System Settings → Privacy & Security → "Open Anyway".)

## NDI license
The NDI SDK License allows royalty-free redistribution of the NDI library inside your app, subject to its terms (latest SDK version,
NDI trademark policy, and the end-user clause in section 3d of the agreement). Read `vendor/ndi-sdk/NDI SDK License Agreement.pdf`,
and keep THIRD-PARTY-NOTICES.txt in the DMG.
