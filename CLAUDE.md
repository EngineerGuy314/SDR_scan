# SDR_scan - Project Instructions

A small Windows .exe, with Firefox as its user interface, that makes **HDSDR v2.81** scan frequencies and records what it hears.
Same architecture, limits and working style as **QwikPLC_NG** (`C:\ClaudeProjects\QwikPLC_NG`, read its CLAUDE.md for background; never change that project from here).

## Functional requirements (from the user, 2026-12-16)

- Works with **HDSDR v2.81**, which is connected to an SDR receiver.
- Tells HDSDR to tune to frequencies one after another: either **fixed hops through a range** or a **list of frequencies**.
- A **nice GUI in Firefox** to manage the ranges and lists.
- When the signal level is above a **threshold**: stay on that frequency, **record the audio to a file**, and name the file with **date, time and frequency**.
- Raw audio reaches SDR_scan through the user's existing **virtual audio cable**.
- Settings are **retentive in a local CSV file** next to the .exe.

## Required architecture (same as QwikPLC_NG)

- Backend: plain **C** only. Frontend: plain **HTML, CSS, JavaScript** (`index.html`, `style.css`, `app.js`, separate files next to the .exe).
- **No frameworks or libraries**, no runtime dependencies beyond Windows and Firefox (plus HDSDR, a virtual COM port pair and a virtual audio cable).
- Toolchain: **w64devkit (MinGW-w64 gcc)** on PATH; `build.bat` -> `app\SDR_scan.exe`, linked `-static`.
- The .exe runs a tiny web server on **127.0.0.1 only**, port **8064** (tries up to 8073), so it can run beside QwikPLC_NG (8044). Opens Firefox at startup. Host/Origin checks.
- **Quit** button, plus heartbeat: closes itself when the page is silent for 10 s. Console window stays visible for messages.
- No registry settings.

## How SDR_scan and HDSDR communicate

| Need | Method |
|---|---|
| Tune, change mode | **CAT over a virtual COM port pair** (HDSDR: F7 Options > CAT to HDSDR). Kenwood-style text: `FA00007200000;` = tune (11 digits, Hz), `MD4;` = mode (1 LSB, 2 USB, 3 CW, 4 FM, 5 AM) |
| Audio | **Virtual audio cable**: HDSDR's RX output -> SDR_scan's audio input (waveIn, 48 kHz 16-bit mono) |
| Signal level | **Squelch + audio threshold (decided 2026-12-16, tested OK by user):** set HDSDR's squelch (click its S-meter scale) so audio is silent without a signal; SDR_scan compares the average audio level with its own threshold. CAT `SM;` is not usable: it answered `SM0000;` on a strong local station |

Notes:
- HDSDR's published command list has only FA, MD, TX and RX. Link test on the real v2.81 (2026-12-16): `FA;` -> frequency, `MD;` -> mode, `IF;` -> status, `SM;` -> `SM0000;`, `SM0;` and `ID;` -> no answer.
- Considered for the signal level: HDSDR's S-meter CSV logging (Insert key). Rejected: a forum user found the data stays in memory until logging is stopped.
- Audio device names: Windows cuts them at 31 characters; trailing spaces are dropped everywhere (VB-Cable's name ends in one).
- RTS and DTR are kept **low**: HDSDR takes a high CTS/DCD as "transmit". TX commands are blocked.
- Alternatives rejected: DDE (HDSDR is the client, and it only takes frequency); command line `-tune` (set at launch).
- HDSDR follows big frequency jumps by itself (confirmed by user 2026-12-16).
- **Sound arrives late** (sound card + cable buffers). If the settle time is shorter than that delay, signals are logged on the NEXT frequency. Hence the **Measure** button, which times it and sets the settle time.

## Staged plan - only build the stage the user has asked for

1. **Phase 1 - HDSDR link test.** **Done - tested OK by user 2026-12-16** (tuning, audio, squelch detection, big jumps).
2. **Phase 2 - scanning (version 0.2.0):** range (start, stop, step, mode) or frequency list (on/off, MHz, mode, name); Start / Stop / Skip; settle, listen, hang, longest stay; Measure button; position strip; "Signals found" table (latest 50, in memory only) with Add to list. **Done - tested OK by user 2026-12-16** (Measure: sound up to 297 ms late, settle set to 400 ms; stations on correct frequencies).
3. **Phase 3 - recording (version 0.3.1):** one WAV per signal in `app\recordings`, named `<MHz, 3 decimals>_<strength>_<hhmmss>.wav`, e.g. `162.550_770_155310.wav` (user's format, no date; local time the signal began; `_2` is added if the name exists). User's decisions: skip signals under 1 s (adjustable), record only while scanning. Record on/off checkbox, recording status per signal, button to open the folder. **Recording tested OK by user 2026-12-16; the 0.3.1 file names await user test.**
4. **Phase 4 - GUI polish:** list of recordings with playback, lockout of unwanted frequencies, named lists.

## Program structure (phase 3)

- `src\main.c` - web server, heartbeat (10 s; 60 s while scanning, because background tabs are slow), Firefox launch, console log. Endpoints: `GET /api/state` (polled every 100 ms, also the heartbeat; includes scan status and hits), `GET /api/devices`, `GET /api/scan` (scan settings), `POST /api/config` (`port`, `baud`, `audio`, `threshold`), `POST /api/scan/config` (`source`, `start`, `stop`, `step`, `range_mode`, `settle`, `listen`, `hang`, `max_stay`, `record`, `min_record`, `list` = lines `hz,mode,on,name`), `POST /api/scan/run` (`cmd` = start, stop, skip, clear, measure, folder), and while not scanning `POST /api/tune`, `/api/test`, `/api/cat`; `POST /api/quit`.
- `src\scan.c/.h` - scanner thread and scan settings. Per step: tune -> settle -> check that HDSDR really moved (one retry) -> forget old sound -> listen -> `follow_signal()` until hang or longest stay. `follow_signal()` also records. A missing port, HDSDR or audio shows WAITING and is retried every second. Max 300 list rows, 100000 range steps.
- `src\record.c/.h` - writes the WAV files (48 kHz, 16-bit, mono, about 5.5 MB per minute). The header is refreshed every 5 s, so a file stays playable after a crash. Stops recording below 200 MB free disk space; scanning goes on.
- Strength in the file name: loudest 50 ms of the recording, `1000 + 10 x dBFS`, 000-999 (770 = -23.0 dB). It is AUDIO loudness, not RF level, because HDSDR's `SM;` only answers 0. Checked on 14 of the user's airband recordings: -43 to -14 dB, so it does tell signals apart. Until finished a file is called `<MHz>_rec_<hhmmss>.wav`. Possible real source, not tried: HDSDR's S-meter CSV log (Insert key), stopped and restarted per signal.
- Recording details: the file is created only once a signal has lasted the minimum length, so short signals never touch the disk; until then the sound waits in audio.c's 30 s history. Starts up to 0.5 s before the signal but never with sound from before the settle time ended; silence at the end is cut to 0.3 s. New file after 4 hours.
- `src\radio.c/.h` - settings file and CAT link thread (polls `FA;` every 200 ms).
- `src\cat.c/.h` - serial port; not thread-safe on its own.
- `src\audio.c/.h` - audio input thread, level per 50 ms block. Signal = 2 loud blocks in a row (ignores clicks), held 500 ms.
- Lock order: `g_cat_lock` -> radio `g_lock` -> scan `g_lock`. scan.c never calls radio.c while holding its lock.
- Links `ws2_32`, `shell32`, `winmm`.

## Settings file

`app\sdr_scan_settings.csv`, one `name,value` per line, `#` = note, rewritten via a temp file on every change: `cat_port`, `cat_baud`, `audio_input`, `threshold_db`, `tune_hz`, `mode`, `scan_source` (range/list), `range_start_hz`, `range_stop_hz`, `range_step_hz`, `range_mode`, `settle_ms`, `listen_ms`, `hang_ms`, `max_stay_s`, `record` (0/1), `min_record_ms`, and one `freq,<Hz>,<mode>,<1 = scan it>,<name>` per list row (names may contain commas). Scanning never starts by itself at launch.

## Assumptions made (user to correct)

- SDR hardware was not specified; it doesn't matter here because HDSDR handles the receiver.

## Backup (GitHub)

- Backed up to the **private** repo **https://github.com/EngineerGuy314/SDR_scan** (branch `main`). Keep it private.
- **Every time a working change is delivered to this folder, also commit and push it to that repo** with a short message saying what changed, including the rebuilt `app\SDR_scan.exe`. At the start of a session, compare the PC folder with the repo and back up any edits the user made in between.
- Mirrored: everything, including `app\SDR_scan.exe` and `app\sdr_scan_settings.csv` (it holds the frequency lists), except `app\recordings\` (large WAV files, PC only) and build intermediates (see `.gitignore`).

## Rules

- Record decisions here as they are made; this file is the single source of truth for the project.
