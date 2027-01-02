# Waveshare ESP32-S3-Touch-AMOLED-2.16

A full-duplex voice satellite for Home Assistant Assist:

- **Microphones**: dual MEMS mics via the ES7210 ADC (TDM 4-slot). The board
  also routes the speaker output back into the ADC (MIC3) as a **hardware AEC
  reference**.
- **Speaker**: ES8311 DAC + 3 W amplifier. Both directions share one I2S port,
  which lets the wake word keep listening while the answer plays.
- **Audio front-end**: its own echo canceller fed by the second microphone and the
  hardware reference, so "Stop" is heard over an answer. The ESP-SR AFE, with
  optional NSNet2 noise suppression from a flash partition, can be selected instead.
- **Display**: 2.16" 480×480 AMOLED with a custom LVGL UI (clock, weather, apps,
  settings, internet radio, volume overlay).
- **Power**: AXP2101 PMU with charger defaults that match the vendor firmware, a
  `Charging Enabled` switch, and a firmware safety floor at 10 % battery.

Entities you get in Home Assistant (beyond the standard diagnostics):

| Entity | Purpose |
|--------|---------|
| `media_player.*_media_player` | the speaker (TTS, music, radio) |
| `assist_satellite.*_assist_satellite` | the voice assistant satellite |
| `switch.*_wake_word` / `binary_sensor.*_wake_word_listening` | wake word on/off and "is it listening" |
| `select.*_wake_word` | wake word model/phrase selection |
| `number.*_stop_word_cutoff` | how easily "stop" is recognised (lower = more easily) |
| `number.*_mic_analog_gain` | ES7210 analog PGA (input level) |
| `light.*_display_brightness` | backlight |
| `sensor.*_battery_level` / `_battery_voltage` / `switch.*_charging_enabled` | battery and charging |
| `sensor.*_last_reply_stall` | when a spoken reply last went silent halfway, with the Wi-Fi and memory state |
| `button.*` | restart, shutdown, power off, calibrate IMU, factory reset |

The LVGL framebuffer is also served as a JPEG on `http://<device-ip>:8080/screenshot`.

## Install

1. Add the [required secrets](../../README.md#1-add-the-secrets-esphome-needs).
2. Create the device config from
   [`examples/waveshare-amoled-216.yaml`](../examples/waveshare-amoled-216.yaml),
   set `name`, `friendly_name` and `friendly_name_slug`, then **Install** once
   over USB (see below).
3. In Home Assistant: **Settings → Devices & Services → ESPHome** discovers it —
   add it with `api_key` from your `secrets.yaml`.
4. Assign it to a voice assistant: **Settings → Voice assistants** → pick your
   pipeline for the new satellite (the wake word runs on the device).

## First flash (once per board)

A new board needs one USB flash to get ESPHome on it, like any other ESPHome device.
After it, everything is OTA. Either:

- **ESPHome dashboard (browser Web Serial)**: plug the board into the computer
  running the browser, then **Install → Connect the board to a USB port of your
  computer**, pick the serial port and wait.
- **Manual**: **Install → Manual download**, pick the **Factory** format, then
  flash the `.bin` with [ESPHome Web](https://web.esphome.io/) or:

  ```bash
  esptool --chip esp32s3 --port /dev/ttyACM0 --baud 460800 \
    write-flash 0x0 firmware.factory.bin
  ```

Boards installed with v1.1.0 or older have a custom partition table with a `model`
partition. Nothing has to be done: they keep it, and OTA updates work as before.

### Verify

```bash
esphome logs your-device.yaml --device <ip>
```

- `ES7210 for AEC: 0x01 0x..->0x.. (ADC clocks on …) — slot order MIC1, MIC3, MIC2, MIC4`
  → the echo reference works.
- `Echo canceller: avg … ms, max … ms per 16 ms` every 10 s → the default front-end
  is running.

## Updates

OTA only: reinstall from the dashboard, or `esphome upload <file>.yaml`. Your WiFi
credentials and settings survive.

## Tuning the audio front-end

The device ships with the tuned defaults:

| Setting | Default | Why |
|---------|---------|-----|
| `Audio Frontend` | `echo canceller` | hears "Stop" over an answer more often than the ESP-SR one |
| `AEC Mic Mode` | `mic2` | the speaker reaches it with less distortion |
| `Mic Analog Gain` | 18 dB | at 30 dB the speaker clipped the microphone, which no canceller can repair |
| `AEC Gain` | 14 | makes up for the lower input gain |
| `Stop Word Cutoff` | 0.15 | while an answer plays; 0.40 is used while you make a request |
| `Barge-in Level` | 5000 | off in practice: any sound could end an answer. 200 brings it back |

**`AEC Gain` and `Stop Word Cutoff` are remembered on the device**, so a board that ran
an older version keeps its old values until you change them: set them to 14 and 0.15
once.

If you use speaker recognition, enrol the voices again after changing the microphone,
the gain or the front-end: the same voice sounds different to it.

Everything is readable/writable from Home Assistant if you include the extra
package — add this line under `packages:` in your config:

```yaml
  advanced_audio: github://notf0und/irabelle-esphome-devices/devices/waveshare-amoled-216/advanced-audio.yaml@main
```

That exposes:

- `AEC Gain`, `AEC NLP Level`, `AEC Mode`, `AEC Filter Length`, `AEC Ref Source`,
  `AFE Type`, `AFE NS`, `AFE AGC`, `Barge-in Level`
- diagnostics: `AEC In/Out RMS`, `AEC Suppress dB`, `AEC Ref Fill`,
  `Mic Ch0..3 RMS`, `Mic RX Frames/Empty`, `Mic TDM Mode`, `AFE Models`,
  `AFE Type Active`, `Audio Frontend Active`
- `AEC Test Tone` button (4 s 1 kHz straight into the I2S output) — the fastest
  way to check the echo path.

`AFE Type = vc` is refused on purpose: it crashes ESP-SR on this hardware.

The device package itself has the tools used for that tuning, all off by default:
`Mic Debug Tap` (raw microphone + reference over UDP, port 5007), `CPU Stats Log`,
and `Stop Word Test` with `Test Inject Level`, which mixes a synthetic "Stop." into
the microphone signal to check that it is still heard over the speaker.

## Optional extras

### Live captions

The screen shows at most two rows: what you are saying, as you say it, and then the
reply, with the word being spoken highlighted. It works without any setup, but then
your words appear only when you have finished and the reply follows an estimated
pace. For the full version Home Assistant has to relay two MQTT topics:

- `voicebm/live`: what is being said, and by whom. From VoiceBM in
  [irabelle-stack](https://github.com/notf0und/irabelle-stack), with
  `VOICEBM_LIVE_STT_MODEL` set.
- `tts/captions`: when each phrase and word of the reply is spoken. From
  `pocket-tts2` in the same repository, with `POCKET_TTS_CAPTION_TOPIC` set.

Then add the automation in
[`homeassistant-automation.yaml`](../components/live_captions/homeassistant-automation.yaml)
to Home Assistant. If you changed the device's `name`, change it in the two
`esphome.waveshare_amoled_216_...` actions too.

`Caption Lead` moves the text if it runs ahead of or behind the voice; 0 should be
right.

### Battery band automation

This firmware prevents charging from being disabled at or below 10 % (hard
floor, works even when Home Assistant is offline). For day-to-day battery
longevity, keep the pack in a 65–75 % band with an automation: switch
`switch.<device>_charging_enabled` **on** below 65 %, **off** above 75 %.

### Microphone streaming

`switch.*_stream_audio` pushes raw 16 kHz mono PCM to `stream_ip:stream_port`
(default `127.0.0.1:5005`, both editable as `text` entities in HA). Useful for
debugging/voice tooling; leave the switch off otherwise.

### Internet radio

The radios app plays stream URLs on the device itself. Two gotchas:

- The speaker pipeline only plays formats ESPHome can *identify* (MP3, FLAC,
  WAV; Ogg/Opus only with an `.opus` URL or `codecs: opus`). A wrong format
  fails with `Media reader encountered an error` while the media player still
  says `playing`.
- Playing a URL that HA must transcode (AAC/AAC+/HLS) goes through Home
  Assistant (`homeassistant.action`), which requires the ESPHome integration
  option **“Allow the device to make Home Assistant service calls”** for this
  device (off by default). The radio app uses that for some stations.

### ESP-SR noise suppression

Not needed, and not recommended: it clipped words and hurt speech recognition. It only
works with `Audio Frontend` set to `afe`, and it is the only thing that needs a custom
partition table, with a 2 MB `model` partition at `0xD90000`. To try it:

1. Copy [`partitions.csv`](../devices/waveshare-amoled-216/partitions.csv) next to your
   device YAML and add this to it:

   ```yaml
   esp32:
     partitions: partitions.csv
   ```

2. Flash the factory image over USB, as in [First flash](#first-flash-once-per-board).
3. Then, always **after** the factory image, write the
   [models](https://raw.githubusercontent.com/notf0und/irabelle-esphome-devices/main/devices/waveshare-amoled-216/srmodels.bin):

   ```bash
   esptool --chip esp32s3 --port /dev/ttyACM0 --baud 460800 \
     write-flash 0xD90000 srmodels.bin
   ```

4. Set `Audio Frontend` to `afe`, and `AFE NS` to `nsnet` (advanced audio package).
   The log must say `AFE: loaded esp-sr models from the 'model' partition`.

### Screenshot

`curl -o screen.jpg http://<device-ip>:8080/screenshot`. Only meaningful right
after a full-screen refresh (LVGL renders partial frames); the UI has a
`Radio Test Redraw` button that forces one when you need to capture.

## Troubleshooting

| Symptom | Cause / fix |
|---------|-------------|
| `AFE: 'model' partition present but empty/invalid` | Only matters for [ESP-SR noise suppression](#esp-sr-noise-suppression). Write `srmodels.bin` at `0xD90000`, after the factory image. |
| `AFE: no esp-sr models (no 'model' partition, no embedded blob)` | Normal with the standard partition table. Only [ESP-SR noise suppression](#esp-sr-noise-suppression) needs them. |
| Wake word dead, display shows a red line | The wake word is muted (long press of PWRON toggles it). Check the `Wake Word` switch in HA, or press the power button briefly. |
| Audio sounds slow / chipmunk after switching radio stations | Fixed by the bundled `resampler` component; make sure `external_components` was not stripped from the package. |
| Device answers the API and then drops | Too many `esphome logs` clients against the board (24-socket pool). Keep one. |
| `AFE_TYPE_VC` keeps reverting to `fd` | Intentional: `vc` panics ESP-SR here. |

## How the pieces fit

```
devices/waveshare-amoled-216/
├── waveshare-amoled-216.yaml   device package (this is the file you include)
├── advanced-audio.yaml         optional tuning entities + diagnostics
├── apps/                       LVGL apps (radio, settings pages)
├── sounds/                     wake word / boot / timer prompts
├── partitions.csv              optional table with a 2 MB model partition
├── srmodels.bin                optional ESP-SR models (NSNet2 + VADNet), 626 KB
└── scripts/                    flash-usb.sh, pack-models.sh, pack_model.py
```

The heavy lifting lives in [`components/`](../components):

- `waveshare_duplex_audio` — single I2S port used in both directions (TDM
  4-slot), ES7210 TDM setup including the ADC3/ADC4 clock un-gating that makes
  the AEC reference audible, ESP-SR AFE integration, energy barge-in.
- `live_captions` — the text logic for both captions, with its test in `tests/`.
- `spi_bounce` — a fixed buffer for display transfers, so drawing keeps working when
  internal memory runs low during a reply.
- `axp2101` — PMU: charger defaults, `Charging Enabled` switch, 10 % floor.
- `lvgl_screenshot` — JPEG snapshot of the LVGL draw buffer over HTTP.
- `sh_radio`, `resampler`, `stream_microphone` — radio directory, patched
  resampler for stream rate changes, raw mic streaming.

`packages/` holds the shared base (`wifi`, `api`, `ota`, `time`, `logger`, …)
and the AMOLED hardware definition with its LVGL pages.
