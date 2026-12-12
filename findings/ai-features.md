# AI Features Findings

## Summary

The 7MOOBOX BCR2 V10 / Towsen camera's AI person detection **works** — with
a twist that fooled us for a while: there are **no RKNN model files anywhere
on the device**, yet detection demonstrably runs. The models are embedded
inside the `app_media` binary (loaded via memfd at startup), so there is
nothing to find on the filesystem. The visible symptom is a **blue bounding
box drawn around people** in the video — on the stock firmware and on our
modified firmware / custom `rtspd` alike.

> Correction to our earlier conclusion: "no model files found ⇒ detection is
> broken/missing" was wrong. No files exist because none are needed.

## The blue bounding box

Point the camera at a person and a blue rectangle tracks them, on **both**
the main (HEVC) and sub (H.264) streams. This is RockIVA
(`ROCKIVA_*` symbols are present in `app_media`) drawing its person-detection
results into the frames before encoding — the boxes are burned into the
encoded video, not an overlay added by the RTSP server, which is why they
appear identically on stock `mortsp` and on our `rtspd`.

Evidence gathered on the modified firmware:

- No `.rkmodel` / `.rkNN` / `.json` model or config files exist in
  `/moobox`, `/oem`, `/etc`, or anywhere else searched.
- `/proc/<app_media-pid>/maps` shows no model files mapped — only libc,
  `/dev/mem`, `/dev/video13/14`, and dmabuf/NPU mappings
  (`/dev/rknpu`, `/dmabuf:*.npu`). Open FDs show the models were loaded from
  embedded blobs via `/memfd:vmpi` and the originals closed.
- Detection is live: the box follows a moving person in real time.
- `/oem/usr/share/` contains only `vqefiles/` (audio), `iqfiles/` (ISP
  tuning), and `avs_calib/` — no models.

An early `app_media` log line (`rknn_init fail! ret=-1`, model magic
`d5d5d5d5…`) reflects a failed attempt to load a model from an external
path; the embedded-model path is what actually runs. Treat "files missing"
as "files never shipped", not as corruption.

## Can the boxes be turned off?

`app_media` prints its internal IVA config struct at startup (the log call
site is around VA `0x13da4`–`0x142xx` in the stock binary); the
`draw_enable` field is byte **offset 16** of that struct. There is no
config file to edit — on stock firmware `app_boot` would supply the config
over IPC at runtime, and since our firmware doesn't run `app_boot`, the
binary's compiled-in default (`draw_enable = 1`) stands.

Options if you want clean frames:

1. **Binary-patch the default** in `app_media` (find the initializer that
   sets cfg byte 16 to 1 and flip it to 0). Detection would still run on
   the NPU; only the drawing would stop. This is the clean fix and the
   field location is known, but the initializer is reached indirectly, so
   it needs a bit more RE.
2. Accept the boxes (they're also present on stock firmware, so this is
   parity, not a regression from our changes).

## Components

| Component | Purpose | Status |
|-----------|---------|--------|
| ROCKIVA (in `app_media`) | Person/object detection, boxes drawn pre-encode | ✅ Working (embedded models) |
| RKNN runtime | NPU inference for the embedded models | ✅ Working (`/dev/rknpu` in use) |
| RockX SDK | High-level AI plumbing inside `app_media` | ✅ Working (embedded path) |
| IVS | Motion detection | ✅ Working (`MDEnable=1`) |
| AINR / beamforming | AI audio processing | ✅ Initialized |
| AIQ v6.0x8.2_p1 | AI Image Quality (ISP AE/AWB…) | ✅ Working |

Note: detection metadata is not exposed separately — the boxes exist
only as pixels in the encoded frames. If you need detection events rather
than pixels, you'd have to hook `app_media`'s IVA output (or re-run your own
detector on the RTSP stream).
