# Sound

The game plays through two libraries. Miles (`Mss32.dll`) has the effects, the music and the 3D sounds; Bink plays a film's sound through DirectSound. Neither is lifted or loaded: `recomp/runtime/host/miles.cpp` and `win32_dsound.cpp` answer the calls, and `miles_mixer.cpp` mixes what they ask for, 48 kHz stereo in blocks of 256 frames. `platform/audio_out.cpp` hands the mix to the device by way of SDL, which brings it to the device's own rate and number of speakers.

## What is the same as in the original, and what isn't

Measured from the game's own `Mss32.dll` run in an emulator, and kept as numbers in `winhost_tests`:

- volume and pan: a side's gain is volume^(5/3) times 0.8123 in the middle, the pan's law to the power of 0.3;
- 3D sounds: the gain by distance, rolloff and direction, and the doppler shift;
- 64 handles for samples, 3D samples and streams together; loops, positions in bytes and milliseconds, the callbacks and the answers without a handle.

Different on purpose: the original resamples everything in a straight line between samples to 22050 Hz; here it goes to 48 kHz through a windowed sinc over 32 samples. Changes of volume take a block (5 ms), a sound that is stopped, moved or closed fades over one, and one whose file begins or ends in the middle of a wave comes in over 1 ms and goes out over 3, so none of it clicks. Where everything together would be over full scale, the whole goes down for that moment.

A film's pictures start as much later as its sound takes to the loudspeakers (what is queued, and the device's own turn), and the setting `film_delay` adds to that for headsets and televisions that are later still. None of it happens under virtual time.

## Custom sounds and music

The game looks for every sound by its file name in the `custom` folder beside the program, and in `My Documents/My Games/Sid Meier's Pirates!/Custom`, before its own files. A WAV file there takes the place of the game's of the same name (`TownMain-001.wav`, say). Only where no WAV of that name is found anywhere does the game try the name with `.mp3`, so an MP3 couldn't replace a WAV that is still there. Here an MP3 or FLAC file in one of the `Custom` folders does, for music and speech (what the game plays as a stream), and is played as loud on the whole as the file it replaces; for an effect turn it into a WAV file.

WAV files may be PCM (8, 16, 24 or 32 bits, or 32-bit floats), IMA ADPCM or MP3 inside; MP3 files MPEG-1, 2 and 2.5 layer III at any rate, constant or variable (`recomp/runtime/audio/mp3.cpp`); FLAC files 8 to 24 bits in blocks of one size, as encoders make them (`flac.cpp`). Anything else is refused and named in the log.

## Recording

`--record-sound FILE.wav` writes the mix as it goes to the device, in 32-bit floats, and beside it `FILE.txt`: what was asked of the mixer, each line with the frame of the recording it holds from, sounds named by an FNV-1a hash of their data. `--record-voices` adds `FILE-N.wav` for each voice by itself (`FILE-0.wav` has the fades of sounds broken off), each from the frame its `voice-file` line gives. It needs no sound device; with `--headless --virtual-time` two runs of a script give the same bytes, and the mix can be worked out again from the text and the game's files.
