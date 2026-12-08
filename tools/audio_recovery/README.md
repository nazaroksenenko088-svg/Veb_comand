# WAV recovery

Audacity's C++ recovery core creates a separate copy of a RIFF/WAVE file without
changing the original. It is available at File > Import > Recover damaged WAV,
with a dedicated dialog to select the source and output copy.

The initial version repairs incorrect RIFF/data lengths when the final audio
chunk is truncated, corrects byte-rate/alignment fields derived from the
remaining format metadata, and restores a missing RIFF padding byte. The format
chunk and complete audio frames must still be readable.

It does not recover overwritten sectors, infer missing format metadata, or
repair compressed audio. Always keep the original file and check the recovered
copy before relying on it.

## Build Audacity on Ubuntu 24.04

Install the system development libraries listed in `BUILDING.md`, plus the
packages missing from a minimal Ubuntu image:

```sh
sudo apt-get install build-essential python3-dev libwxgtk3.2-dev libgtk-3-dev \
  libgtk2.0-dev libasound2-dev libjack-jackd2-dev uuid-dev \
  libsndfile1-dev libsoxr-dev libmp3lame-dev \
  libsqlite3-dev libcurl4-openssl-dev libid3tag0-dev libogg-dev \
  libvorbis-dev libflac-dev libflac++-dev liblilv-dev lv2-dev libserd-dev \
  libsord-dev libsratom-dev libsuil-dev libportmidi-dev libportsmf-dev \
  libsbsms-dev libsoundtouch-dev libtwolame-dev portaudio19-dev \
  vamp-plugin-sdk libavcodec-dev libavformat-dev libavutil-dev \
  rapidjson-dev libopusfile-dev libwavpack-dev
```

Configure and build from the repository root:

```sh
cmake -S . -B /tmp/audacity-build -DCMAKE_BUILD_TYPE=Release \
  -Daudacity_conan_enabled=Off -Daudacity_has_vst3=Off
cmake --build /tmp/audacity-build --target Audacity -j2
```

VST3 support is disabled in this configuration because the VST3 SDK is not
included in this checkout. Other available audio modules are built.

Build and run the focused standalone C++ tests with:

```sh
c++ -std=c++17 -Wall -Wextra -Werror -Isrc tests/test_wav_recovery.cpp src/import/WavRecovery.cpp -o /tmp/test_wav_recovery
/tmp/test_wav_recovery
```

On systems with AddressSanitizer and UndefinedBehaviorSanitizer support, add
`-fsanitize=address,undefined -fno-omit-frame-pointer` to the compiler command.
