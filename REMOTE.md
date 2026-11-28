# Vectis Remote — control from a phone or tablet

A no-video control surface (switching, mixer faders, lower thirds, keyers, players) that talks to Vectis Studio over your Wi-Fi.

1. In Vectis Studio click **📱 Remote** (top bar) → **TURN ON**. macOS may ask once to allow incoming connections: choose Allow.
2. On the phone, scan the QR code (or type the address shown) and enter the 6-digit PIN once. The device stays paired.
3. Tip: iPhone/iPad → Share → **Add to Home Screen** for a full-screen remote.

**Safety:** off by default; only people on the same network who know the PIN can pair (5 wrong tries = 1-minute lockout); the remote runs on its own port (8421) and can never change settings, see stream keys, or open files — it only gets the commands listed in `engine/remote.cpp`. Use **New PIN** or **Disconnect all devices** to cut access. Traffic is plain HTTP on your local network, so use a network you trust.
