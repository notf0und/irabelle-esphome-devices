# Changelog

## Unreleased

**Before updating the Waveshare:** if your config includes `advanced-audio.yaml`, remove
that line: the file is gone. No USB flash is needed. **If you use live captions, also
update the [Home Assistant automation](components/live_captions/homeassistant-automation.yaml)
and `pocket-tts2`.**

- **"Stop" no longer triggers by itself** at the beginning of an answer: it is ignored in
  the first 2 seconds, while the echo canceller is still adjusting.
- **"Stop" also ends the generating of the answer**, so the next one is not slowed down.
- **Pausing the radio no longer cuts the device off from the network.** A pause longer
  than 3 seconds closes the stream; play starts the station again.
- **Background voices and music do not end a request** or appear as its text: the new
  `speech_gate` passes sound on only when somebody speaks up.
- **The radio gets quieter instead of silent** while you talk, and stays so until the
  answer has ended.
- **A sound after the wake word**, so you need not look at the screen. It plays when you
  pause after "Okay Nabu"; when you go straight on with your request it stays quiet. Turn
  it off with the new `Wake Sound` switch.
- **"Stop" silences an answer at once**: the second of sound that was already waiting in
  the speaker is thrown away.
- **New `Timer Ringing` switch**: on while a timer rings; turn it off to stop the alarm
  from Home Assistant.
- **Errors are shown on the screen** in plain words, also when an answer has no sound.
- **No more squares in the captions**: dashes, curly quotes, accents and Russian letters
  are shown, and emoji are left out. Request and answer have the same text size.
- **ESP-SR is gone**, with its models, partition table and USB scripts. The own echo
  canceller is the only front-end. Boards with the old partition table keep working.
- **The sound settings are fixed now**, so old stored values no longer matter. `Stop Word
  Cutoff`, `AEC Gain`, `Mic Analog Gain`, `Audio Frontend`, `Barge-in Level`, `Caption
  Lead` and the test entities are gone. What helps to find problems is in the optional
  [`debug.yaml`](docs/waveshare-amoled-216.md#finding-problems).

## v1.2.0 — 2027-01-02

**Before updating the Waveshare:** it now needs ESPHome 2026.12.3 or newer. No USB
flash is needed. **Afterwards, set `AEC Gain` to 14 (in the advanced audio package) and
`Stop Word Cutoff` to 0.15 once**: the board remembers the old values, and the new
microphone settings are too quiet with the old gain.

- **"Stop" works during the whole answer.** It used to be switched off about 8 seconds
  into a long answer, and the stop command then went to the music player instead.
- **"Stop" is heard over the speaker far more often**: the speaker no longer clips the
  microphone (second microphone, 18 dB instead of 30 dB), a new echo canceller replaces
  ESP-SR's by default, and a real "Stop" is no longer rejected by the voice check.
- **Requests are not cut off** by words that sound like it ("tell me a story", "turn off
  the light"). While you make a request, "Stop" cancels only when said on its own.
- **Other sounds no longer interrupt an answer**: `Barge-in Level` is now 5000, off in
  practice. Set it to 200 for the old behaviour.
- esp-sr 3.0.0. `Audio Frontend` has a third option, `echo canceller`, the new default.
- **No special partition table or model flash for new boards**: a normal USB install is
  enough. Boards that have the old table keep it and need nothing. Only ESP-SR's noise
  suppression still needs it, now an [optional extra](https://github.com/notf0und/irabelle-esphome-devices/blob/v1.2.0/docs/waveshare-amoled-216.md#esp-sr-noise-suppression).
- The wake word runs on the other CPU core, which leaves more room during answers.
- `Stream` and `Mic Tap` ports no longer overwrite each other's stored value.
- If you use speaker recognition, enrol the voices again: they sound different now.

## v1.1.0 — 2027-01-02

**Before updating the Waveshare:** it now needs ESPHome 2026.11.1 or newer. No USB
flash is needed.

- **Live captions**: your words appear while you say them, with the speaker's name,
  and the word being spoken in the reply is highlighted. At most two rows, so the
  clock and weather are never covered. Needs the Home Assistant automation and the
  servers described in [the guide](docs/waveshare-amoled-216.md#live-captions);
  without them the text follows an estimated pace.
- **Speech recognition**: a proper anti-alias filter on the microphone, noise
  suppression off by default (on the device and in Home Assistant) because it clipped
  words, and AEC gain 3.5 instead of 8.0. A board that already stored 8.0 keeps it:
  set `AEC Gain` once with the advanced audio package.
- **No lost microphone audio during replies**: capture, processing and output run in
  separate tasks, and the audio front-end recovers by itself if it cannot start.
- **"Stop"**: adjustable `Stop Word Cutoff`; saying it after a follow-up question no
  longer starts listening again.
- **Only "Okay Nabu" is loaded.** `hey_jarvis` and `hey_mycroft` were removed: each
  extra model costs CPU that is short while a reply plays.
- **Interrupted replies**: if the audio stops arriving, the text is hidden after 3 s
  and the reply ends after 8 s. `Last Reply Stall` records when and why.
- **Smoother screen**: display transfers use a fixed buffer, which fixes missing text
  and purple lines when memory runs low.
- **Uptime is now a numeric sensor in seconds**, no longer a text sensor. Dashboards
  or automations that used the text need changing. This also applies to the GL-S10.
- **Advanced audio**: `AFE NS` is now off / webrtc / nsnet; `Chunk Interval` is gone.
- Diagnostics: `Mic Debug Tap`, `CPU Stats Log`, `Stop Word Test`, `Test Inject Level`.
- **Waveshare AMOLED 2.16**: the screen no longer times out while a long TTS
  answer is still playing (the idle check now also waits for the announcement
  and the queued audio, not only the voice-assistant run).
- **sh_radio**: a radio that was paused or stopped (on-screen pause button, HA,
  media player entity) is no longer restarted after a wake-word interaction;
  only a station that was actually playing is resumed.

## v1.0.0 — 2026-10-19

First public release.

- **Waveshare ESP32-S3-Touch-AMOLED-2.16** device package:
  - duplex I2S (ES7210 TDM 4-slot + ES8311), hardware AEC reference (MIC3),
    ESP-SR AFE `"MR"` with NSNet2 models from a 2 MB `model` partition
  - `fd` echo canceller with aggressive NLP, energy barge-in (2.5 s guard)
  - tuned defaults that persist across reboots (AEC gain 8.0, NLP aggressive)
  - LVGL UI with clock/weather/apps/settings, internet-radio app, screenshot
    endpoint on `:8080`
  - AXP2101 PMU: charger defaults, `Charging Enabled` switch, 10 % safety floor
  - optional `advanced-audio.yaml` package exposing 30 tuning/diagnostic entities
  - `partitions.csv` + `srmodels.bin` + one-time USB flash script and guide
- **GL-S10 Bluetooth proxy** device package (LEDs, buttons, active proxy).
- Shared `packages/common` (wifi/api/ota/logger/time/uptime/captive portal) and
  the six custom components the devices need, all installed from this repo.
