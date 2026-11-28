# Recording clips

**● REC** (Record panel, or the red REC button on the phone remote) records the program output — video and audio, exactly what viewers get, including lower thirds, keyers and the mixer — to an MP4 in `~/Movies/Vectis Studio/`.

- Quality: 1080p High (12 Mbps), 1080p Standard (6 Mbps, default), 720p Small (3 Mbps). Uses the Mac's hardware H.264 encoder (about 3% of one CPU core in testing).
- Files are written in 4-second fragments, so even after a crash or power loss the file plays up to the last few seconds.
- It refuses to start with under 1 GB free and stops itself if the disk is nearly full.
- **Clips list:** ▶ plays in your default player, 📂 shows in Finder, **→ DDR 1 / DDR 2** adds the clip to a video player so you can replay it on air, 🗑 moves it to the Trash (recoverable). Actions only work on files inside the recordings folder.
- Quitting the app while recording asks first and finalizes the file.
