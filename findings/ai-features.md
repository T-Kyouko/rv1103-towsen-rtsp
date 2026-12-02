# AI Features Findings

## Summary

The 7MOOBOX BCR2 V10 / Towsen camera is marketed with "AI" capabilities, but
on the current firmware those features are **non-functional**. The Rockchip
NPU inference stack is present in the binaries, but the actual neural network
model files are missing or corrupt.

## Evidence from `app_media` startup logs

```
rockit version: git-e79a8e324 Fri May 9 06:22:37 2025 +0000
AIQ: AIQ v6.0x8.2_p1                         # AI Image Quality (ISP tuning)
...
E rockx(RockXRKNNInit+527): rknn_init fail! ret=-1
RockXRKNNInit failed                         # RockX AI SDK failed
object_detector                              # Object detection node present
ROCKIVA_Init failure:FFFFFFFF                # IVA object detection FAILED
rknn model magic: d5d5d5d5d5d5d5d5          # Invalid/corrupt model file
MDEnable=1                                   # IVS motion detection ON
IVS CreateChn start, chnId=0                 # Motion detection channel active
```

## Components Found

| Component | Purpose | Status |
|-----------|---------|--------|
| RKNN (Rockchip Neural Network) | NPU hardware inference (INT8) | ❌ Init failed |
| RockX SDK | High-level AI (object detection, face detection) | ❌ Init failed |
| IVA (Intelligent Video Analysis) | Object/person detection on video | ❌ `ROCKIVA_Init failure:FFFFFFFF` |
| IVS (Intelligent Video Surveillance) | Motion detection | ✅ Working (`MDEnable=1`) |
| AINR (AI Noise Reduction) | AI audio noise reduction | ✅ Initialized |
| Beamforming | Audio beamforming for voice pickup | ✅ Initialized |
| AIQ v6.0x8.2_p1 | AI Image Quality (ISP: AE, AWB, etc.) | ✅ Working |

## What This Means

- **Marketed:** AI object detection, person detection, smart alerts via the RV1103's NPU.
- **Reality:** The RKNN model file appears to be missing or corrupt (`d5d5d5d5d5d5d5d5` is not a valid RKNN model magic number). Object detection never initializes.
- **Fallback:** The camera uses basic IVS motion detection (640×384, sensitivity 3, 5-second interval) instead of AI-powered detection.

## Model Files — Not Found

No `.rkNN`, `.rk`, or other neural network model files exist anywhere on the filesystem:

```bash
find / -name '*.rk*' -o -name '*.rkNN' -o -name '*npu*' 2>/dev/null
# Returns nothing relevant
```

The `/oem/usr/share/` directory contains only:
- `vqefiles/` — Audio voice quality enhancement files
- `iqfiles/` — ISP image quality tuning files
- `avs_calib/` — AVS calibration data

## If You Want to Enable AI

The RV1103 has a Rockchip NPU capable of INT8 inference. To get AI detection working you would need:

1. A valid RKNN model file (e.g., MobileNet SSD for object detection)
2. Place it where `app_media` or `mortsp` expects it
3. Ensure the Rockchip NPU driver (`rknpu`) is loaded

Without a valid model, the AI features remain disabled regardless of how much you tweak the userspace binaries.

## Motion Detection Works

IVS motion detection IS functional and can be used for motion-triggered
recording or snapshots. The sub-stream (640×360) at `rtsp://<ip>:8554/stream0:1`
is suitable for motion detection processing.
