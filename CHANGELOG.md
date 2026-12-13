# Changelog

What changes for players in each release. The engineering record behind every change is in
[docs/progress-log.md](docs/progress-log.md).

## v0.6.0 (10 December 2026)

**Performance**
- Far fewer stutters: saving a new shader no longer holds up the GPU. The shader caches now live in one growing file
  each (`sdmc:/lswtcs/glprogs2/progs.pack`, `sdmc:/lswtcs/mesacache/lsw_glsl.pack`) instead of thousands of small
  files. In sessions that alternated both ways every 1-2 minutes, GPU stalls behind SD card writes were 0 s in all 6
  pack phases, against up to 2.6 s per phase with loose files; saving a shader takes about 7 ms of card time instead of
  220 ms (longest 5.8 s before).
- The saved shader list, read in the background after launch, is ready in about 2 s instead of 48 s, so saved shaders
  are prepared sooner and the SD card is free earlier. The first launch of this version packs the existing files once,
  in the background (about a minute of card writes); the old files are kept. `LSWTCS_SDPACK=0` in `env.txt` writes
  loose files again.
- The app's own small SD card writes (logs, shader order) go out in batches (about 0.4 s of card time per minute
  instead of 5 s), and the GPU driver's saved translations (`lsw_nvc0.bin`) load about five times faster.
- Heavy scenes in handheld are faster: the thread that reads the GPU's command stream clears less memory per draw (its
  CPU time -9 % in the test session; frame rate in scenes of 1300+ draws +12.6 %, 90 % interval +1.6 to +30.8 %). The
  game's generated code also stops rewriting the CPU's float mode around vector operations. Both came from the LEGO
  LOTR port, which runs on this same runtime.
- The GPU command reader may also use the first CPU core when it is idle, so the frame waits less for it (5.9 to
  4.7 ms per heavy frame in handheld, median).

## v0.5.0 (21 November 2026)

**Title movie**
- The movie that plays when the title screen is left idle now plays at full speed with a clean picture: its video is
  decoded with FFmpeg's WMV3/VC-1 decoder instead of the game's own, which ran at about a third of real time. The
  tearing is gone (the game now waits for the renderer before reusing a picture), and the game returns to the title
  when the movie ends instead of hanging on a black screen. `LSWTCS_MOVIEFF=0` in `env.txt` brings back the game's
  decoder.

**Performance**
- The thread that reads the GPU's command stream does less work per frame (about 13 % less CPU time in the test
  session); no change in frame rate was measured.

**Known issues**
- Leaving the title screen idle until the movie plays a second time can leave the movie screen black when the game
  starts a new movie player. The game keeps running: press a button to go on. When it reuses the same player the movie
  plays fine.

## v0.4.0 (18 November 2026)

**Performance**
- Faster heavy scenes in handheld. At the end of each frame the game copies the finished image out of the render
  target; when it then clears that target, the copy is now skipped and the image is handed over instead. In the test
  session the GPU time of heavy frames fell from 26.7 to 25.4 ms (median, about 5 %), and the heaviest areas went from
  32.8 to 34.1 FPS. `LSWTCS_GLHANDOVER=0` in `env.txt` turns it off.
- Saved shader translations (`sdmc:/lswtcs/glprogs2/xlate.bin`) now survive app updates that do not change the shader
  translator, so a new version no longer brings back the first-session stutters for them. This update itself starts
  the file over once.

## v0.3.0 (18 November 2026)

**Performance**
- Far fewer stutters from the second session on. The GPU driver's own compiled shaders are now kept on the SD card too
  (`sdmc:/lswtcs/mesacache/lsw_nvc0.bin`), so each shader program builds in about 28 ms instead of 170-240 ms. In the
  test session the saved shader list was ready 36 s after boot, the waits for shaders at area entries fell from
  0.9-2.6 s in all to 0.1 s, and the longest frame from 1.9 s to 0.6 s.
- The file survives updates of the app (it only depends on the GPU driver), so a new version does not start it over.
  The first session after a clean install builds it, and the first few loaded each session are checked against a
  fresh compile.

## v0.2.0 (16 November 2026)

**Performance**
- Shader translations are saved on the SD card (`sdmc:/lswtcs/glprogs2/xlate.bin`). From the second session, the hub's long first frames (about 0.5-0.9 s) are gone; only areas never visited before still translate.

## v0.1.0 (16 November 2026)

The first release.

**What you can play**
- The story levels, with two-player co-op, native saves and full audio.

**Installing**
- The app reads the game from your own disc's files: `default.xex`, `game.DAT`, `game1.DAT`, `Movies/` and `audio/`.
  No PC tool or emulator is needed to prepare them.
- The game checks those files when it starts, and names any file that is missing or from another version of the game.
- The settings for play are built in; no settings file is needed.
- The app is titled *LEGO Star Wars: The Complete Saga* and uses the game's cover as its icon.

**Performance**
- Four CPU cores from a sphaira forwarder; the fourth runs background work.
- Faster game code (guest memory without `volatile`, profile-guided optimisation) and the handheld GPU at Nintendo's
  460.8 MHz handheld profile.
- Far fewer shader stutters: the shaders the game used are kept on the SD card and prepared in the background, and
  Mesa reuses the translations of identical shader stages.

**Known issue**
- The movie that plays when the title screen is left idle can show corruption and hang at its end. Avoid leaving the
  title screen idle.
