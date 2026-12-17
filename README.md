# SDR_scan

Reminder notes, written December 2026 for version 0.3.1.

## What it is

A small Windows program that turns HDSDR into a scanner. It steps HDSDR through a range or a list of frequencies, stops when it hears something, and records it to a WAV file.

It runs as `app\SDR_scan.exe` (a console window), and its screen is a web page that opens in Firefox. Everything stays on this PC.

## What it needs

- **HDSDR** (used with v2.81) and a working SDR receiver.
- **A pair of linked virtual COM ports** (for example made with com0com). SDR_scan uses one end to tell HDSDR where to tune.
- **A virtual audio cable** (VB-Audio Virtual Cable). It carries HDSDR's sound to SDR_scan.
- **Firefox.**

## One-time setup

1. In HDSDR, press **F7** (Options) > **CAT to HDSDR**. Pick one port of the pair and activate it.
2. In HDSDR, press **F5** (Soundcard). Set the RX output to the virtual audio cable.
3. Start SDR_scan and open **Connection and manual tuning** at the bottom of the page. Pick the *other* port of the pair, the same baud rate, and the recording end of the audio cable.

What worked in 2026: SDR_scan on COM12 at 9600 baud, audio input "CABLE Output (VB-Audio Virtual".

## Each time you use it

1. Start HDSDR and press **Start**.
2. **Set the squelch:** tune to an empty frequency and click HDSDR's S-meter scale just above the level it shows. HDSDR must be silent when there is no signal, or the scan will stop on noise.
3. Start `app\SDR_scan.exe`. Both badges at the top should be green.
4. Choose **Range** (start, stop, step) or **List** (your own frequencies).
5. Click **Start scan**. **Skip** leaves the current frequency.
6. Click **Quit** when done. Closing the Firefox tab also ends the program: after 10 seconds, or 60 while scanning.

## Settings

| Setting | Meaning |
|---|---|
| Signal threshold | Sound louder than this counts as a signal (red line on the meter) |
| Settle | Wait after tuning, because HDSDR's sound arrives late. Tune to a strong station and click **Measure** to set it (400 ms in 2026) |
| Listen | How long to wait for a signal before moving on |
| Hang | How long to stay after a signal ends, in case it comes back |
| Longest stay | Move on after this many seconds, even if the signal is still there. It also limits the length of each recording. 0 = no limit |
| Skip signals shorter than | Shorter signals are not saved |

Settings save themselves in `app\sdr_scan_settings.csv`. Delete that file to start fresh.

## Recordings

Saved in `app\recordings`, only while scanning. Example: `124.350_795_193443.wav`

- `124.350` = frequency in MHz
- `795` = loudest moment, 000 to 999; 10 more = 1 dB louder. This is audio loudness, not radio signal strength.
- `193443` = time the signal began (19:34:43). For the date, look at the file's date in Windows.

They take about 5.5 MB per minute. Old ones are never deleted automatically.

## Overnight log: December 16-17, 2026

Recordings saved from 8:02 PM to 6:46 AM, scanning the list:

| Frequency (MHz) | Contacts |
|---|---|
| 124.350 | 507 |
| 119.750 | 49 |
| 128.400 | 21 |
| 133.875 | 21 |
| 123.800 | 16 |
| 121.500 | 0 |
| 123.450 | 0 |
| 126.850 | 0 |
| 127.350 | 0 |
| **Total** | **614** |

Each recording counts as one contact, so one conversation can count several times. 124.350 was in the list twice, so it was checked twice as often as the others.

## If something is wrong

- **Port not open:** the COM port doesn't exist, or another program is using it.
- **HDSDR: no answer:** CAT isn't activated in HDSDR, or both programs are set to the same end of the pair.
- **Audio: silent on a strong station:** HDSDR isn't started, is muted, the squelch is too high, or its output isn't the virtual cable.
- **Stops on every frequency:** squelch is off or too low, or the threshold is too low.
- **Stations show up one step too high:** Settle is too short. Click **Measure**.
- **Page doesn't open:** start the .exe and go to http://127.0.0.1:8064 (the console window shows the exact address).

## Changing the program

Plain C in `src`, web page in `app` (`index.html`, `style.css`, `app.js`). To rebuild, put w64devkit's `bin` folder on the PATH, quit SDR_scan and run `build.bat`. The design notes and decisions are in `CLAUDE.md`.
