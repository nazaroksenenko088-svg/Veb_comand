# Veb Comand Audio Recovery

An open-source audio-recovery workflow built into this Audacity-based project.
It creates a separate recovered copy and does not modify the source recording.
Recovery runs locally in the application; the documentation website does not
receive or process audio files.

**Documentation:** [Русский](https://veb-comand-audio-recovery-docs.onrender.com/ru/)
· [English](https://veb-comand-audio-recovery-docs.onrender.com/en/)

## What it can do

- Repair selected damaged or truncated PCM/IEEE-float WAV and RF64 files,
  including RF64 files larger than 4 GiB.
- Interpret headerless audio with explicitly selected RAW settings and preview
  the result before saving.
- Export separate complete WAV data chunks as individual fragments.
- Batch-process WAV files or headerless RAW files using one shared RAW format.
- Create a genuine `.mc7` 7z archive containing the original, recovered WAV,
  and a readable text report.

It cannot recover overwritten sectors, reconstruct missing audio-format
metadata automatically, or repair compressed audio. RAW settings are
assumptions; always listen to the result and keep the original file.

## Build and test

See the upstream [Audacity build instructions](BUILDING.md). The recovery
feature also needs LibArchive development files (`libarchive-dev` on Ubuntu).
Feature usage, recovery limitations, and focused test commands are on the
[documentation site](https://veb-comand-audio-recovery-docs.onrender.com/en/).

## Publish the documentation site

The site uses Render's free Static Site hosting and needs no server-side
runtime or audio-upload service (monthly bandwidth and build-minute allowances
still apply). In Render, create a Blueprint from this repository and select
the `audacity3-base` branch; [`render.yaml`](render.yaml) publishes `website/`.
After deployment, Render provides the HTTPS site URL.

## License and attribution

This repository is based on Audacity and includes code with different license
terms. Read [LICENSE.txt](LICENSE.txt), preserve each source file's SPDX
identifier, and retain third-party notices. Moving documentation to a website
does not change the license of the software or remove license obligations.
Documentation is CC BY 3.0 unless otherwise stated in the applicable notices.

The Render static-site configuration is in [`render.yaml`](render.yaml); the
website sources are in [`website/`](website/).
