# Google Cast

> Status: only the Android phone app casts, using Google's Cast SDK
> (`android/app/src/main/kotlin/ng/kithso/android/cast/`). The desktops don't cast, and the
> core has no Cast code. Change this document first, then the code.

## Goals

- Play from the phone to a Chromecast, a TV with Cast built in, or a Cast speaker. The phone
  still decides what plays:
  - the queue, shuffle and up next work the same as they do locally
  - plays still count and scrobble
  - you can set the device's volume
- We don't have our own receiver app. Google's Default Media Receiver (app id `CC1AD845`)
  plays a URL.

Not goals:

- casting from the desktops
- speaker groups set up in Google Home (to us they're ordinary devices, so they should work,
  but they're untested)
- casting videos (the picture is only for the music)

## How it works

The phone sends the device one constant, live stream, served from the phone (`LocalServer.kt`)
for the whole cast, which carries whatever the phone's player is playing:

- A device with a screen gets it as video: HLS, H.264 and AAC in MPEG-TS segments
  (`HlsStream.kt`, `HlsServer.kt`, `TsMuxer.kt`). The picture is the track's
  art, title, artist and album over the art backdrop (`CastRenderer.kt`, `CastPicture.kt`). It's
  still, and changes only with the track, so it's sent at 5 frames a second, and the encoder rests
  once it has made a good segment to repeat (`StillLoop.kt`). The stream's bit rate follows what the network takes (`StreamRate.kt`).
- One without a screen, or that won't play the video, gets only the sound, as one endless WAV
  file (`WavServer.kt`).

The receiver doesn't know about tracks: titles are only in the picture, and it has no next or
previous controls. Skipping, seeking, pausing and the queue are all handled on the phone, which
changes what goes down the stream. Plays are counted on the phone, the same as without Cast.

The Cast SDK handles the rest of the session:

- picking a device
- the device's volume
- ending the session, which stops the receiver

Its own notification and media session are turned off, because the app's media session
already shows what's playing.
