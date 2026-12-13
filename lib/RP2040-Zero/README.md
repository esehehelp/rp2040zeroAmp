# RP2040-Zero KiCad library

Symbol and footprints for the Waveshare RP2040-Zero.

Source: https://github.com/dj505/RP2040-Zero-KiCAD (commit b22a0c1, 2024-10-13), licensed CERN-OHL-P-2.0 (see LICENSE).

Changes from upstream (2026-11-25):

- Footprint split into two variants and renamed (upstream: `RP2040 Zero`).
  - `RP2040-Zero_THT`: castellation SMD pads and Edge.Cuts cutout removed, drill 0.8 -> 1.0 mm, courtyard added.
  - `RP2040-Zero_SMD`: open U-shaped Edge.Cuts cutout closed into a slot and its bottom edge moved 0.1 mm for 0.5 mm copper-to-edge clearance, SMD pad offsets made uniform, courtyard added, attribute set to SMD.
- Symbol: default footprint, footprint filter, datasheet link and description added. Pins unchanged.
- Files converted to KiCad 9 format.

Pad positions were checked against Waveshare's dimension drawing and pinout (https://www.waveshare.com/wiki/RP2040-Zero).
