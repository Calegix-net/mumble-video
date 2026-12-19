# Changelog

What changed in Mumble Video, newest first, written for the people who use it.

This file starts at 1.10.0. Earlier releases are described on the
[releases page](https://github.com/Calegix-net/mumble-video/releases), which is where the notes for
them were written at the time; repeating them here from commit subjects would only be a worse copy.

Versions follow [semantic versioning](https://semver.org/) loosely: the patch number moves for fixes,
the minor number for features, and the fork keeps its own numbering rather than tracking upstream
Mumble's. "Upstream" below always means the Mumble project this is forked from.

## 1.11.0 (2026-12-18)

Most of this release is in the server: a batch of security and crash fixes, many ported from
upstream, and limits on what one user's video can make the server or other viewers do. **Update the
server as well as the clients**; several of these fixes only take effect once the server runs 1.11.0.

### Security

- **The server could send a user someone else's voice.** A voice packet too big to re-encode made the
  server's shared encoder give up but keep the last packet it had built, and the server sent that
  instead: any user could receive the previous speaker's voice, from any channel. Such packets are now
  dropped.
- **Channel passwords were passed on to everyone.** A user joining a password-protected channel sends
  the password as an access token, and the server forwarded it to every other user. A client could
  also set the certificate hash others saw for it (which clients use to recognise friends) and point
  its comment and avatar at someone else's. The server now clears these before forwarding. From
  upstream PR 7541.
- **Guests can no longer log in under a registered user's name.** A client with no certificate and
  no password was let in as a guest wearing that name; it is now refused as "wrong certificate or
  password". From upstream PR 7254.
- **Connections that never log in are dropped.** Anyone able to reach the port could open TLS
  connections and leave them idle until the server ran out of memory or file descriptors. They are
  now closed after `handshaketimeout` seconds, a new `mumble-server.ini` option (default 10, 0 turns
  it off). From upstream PR 7417.
- **Clients that were rejected or have not logged in are ignored.** Their plugin data reached
  logged-in users, and messages a rejected client had already sent were still processed. From
  upstream PR 7339.
- **Bans match only the range they name.** For a prefix that is not a whole number of bytes, the last
  byte was not compared at all, so a ban on `10.16.0.0/20` also banned `10.16.16.0`. From upstream
  PR 7283.
- **Plugin updates are installed only over HTTPS.** An update URL that was not HTTPS, or a redirect
  to one, was followed, so anyone on the network path could swap the plugin the client then loaded.
- **One viewer can no longer make a sharer flood everyone with re-sent video.** Retransmission
  requests are cleaned of duplicates and capped, one viewer gets at most 256 KiB/s of a sender's
  re-sends, and with a 1.11.0 server and sender the re-sent video goes only to the viewer who asked
  for it. Measured with one viewer on a 5 % lossy link: the other viewer used to receive every one of
  the 5229 re-sent fragments; now it receives none.
- **A VP9 stream can no longer make every viewer hold 759 MB.** A 37-byte frame declaring a
  16384x16384 picture did it without showing anything. Decoders now refuse buffers beyond a 4K
  picture and reset when libvpx sizes itself past that; the Windows build's libvpx also refuses such
  a header before allocating.
- **Other ways for one user's video to burden the server or viewers were closed.** Stream starts are
  metered (16 at once, then 2 a second), where cycling them stuttered voice for the whole server; a
  sender can no longer grow a viewer's tiled-share canvas a pixel at a time or send progressive JPEG
  tiles; video permission denials no longer fill the server log; an unsubscribe no longer reveals
  whether a user in a channel you can't enter is sharing; and a sharer who loses the right to share
  has their old streams forgotten instead of replayed to newcomers.
- **Windows: hovering a window in the screen-share picker could make Windows contact a remote file
  server.** A window title starting with a tag was shown as rich text. Titles are now plain text.
- **Windows: another user on the same PC could drive your client** through its control pipe,
  `\\.\pipe\Mumble`, by creating it first. The pipe is now user-only and every connection must come
  from the same user.
- **Windows: OpenSSL 3.5.10**, the long-term support series, replaces 3.2.4, which stopped getting
  fixes in November 2025. It also no longer reads its config from `C:\usr\...`, a folder any local
  user could create. All build images move from Fedora 42 (end of life since May) to Fedora 44.
- **Ice `setTexture` and `getTexture`** refused registered users and went ahead for missing ones.
  From upstream PR 7532.

### Screen sharing

- **The sharer hears when someone starts or stops watching**, a short sound for each, like Discord.
  Only the sharer hears them, at the notification volume, and each can be turned off under
  Settings → Video → Sounds. They work on any server.
- **Shares keep to their frame rate.** The compositor can ignore the rate asked of it, and shares were
  sending far more than their setting, which froze viewers on slower links. The cap is now enforced
  by the client.
- **Sharing the screen your own preview is on no longer loops.** Each repaint of the preview was a new
  frame, which repainted the preview again, forever, and on Windows froze the client. The preview now
  repaints only when the picture changed, at most ten times a second.
- **Long shares no longer pile up memory.** An 11-hour share had grown the client to 670 MB. Linux
  capture holds 3 PipeWire buffers instead of 8, frames are reused, and unwatching a stream frees its
  picture and decoder.
- **After a dropped connection, shares resume only on the same server.** Connecting to a different
  server while they waited announced your camera and screen there.
- **Windows: a region on a scaled monitor other than the primary** was drawn on one monitor and
  cropped from another.
- **Video keeps working on very long connections.** The server now renews a viewer's video keys before
  their sequence runs out, which a busy share could reach in hours (`videorekeysequence`, a new ini
  option).

### The client

- **The window title shows the server you are connected to**, e.g. "Mumble - My Server", so several
  windows can be told apart.
- **Windows: a saved window layout no longer crashes every start.** A client closed while maximized,
  with the video dock across the top, crashed on every start afterwards until the layout was deleted
  from the settings. That is fixed, and a layout that still crashes now costs one start, not every
  start.
- **Linux: cameras are back in the Linux bundle.** It shipped two FFmpeg builds, which left Qt with
  no cameras.
- **Linux: audio backends find their library under any of its names.** When the first name tried was
  missing, every later one failed too, for PipeWire, PulseAudio, JACK and PortAudio. From upstream
  PR 7324.
- **A crash when the user list was emptied is fixed.** From upstream PR 7517.
- **IPv6 addresses are printed correctly** in ban lists, user information and the log. From upstream
  PR 7288.
- **Voice and video keep flowing through a re-key.** The client changed its encryption keys on one
  thread while others were using them.
- **The Linux bundle now needs glibc 2.43** (Fedora 44 or newer). On Debian 13 or Ubuntu 24.04, use
  the flatpak, which does not depend on the system's glibc.

### Server

- **22 crash and routing fixes from upstream PR 7402.** Among them: moving or muting a client that
  was being rejected crashed the server; whispers could reach whoever next got a departed user's
  session or a removed channel's ID; a new channel could inherit a removed one's cached permissions;
  one huge VoiceTarget message stalled audio for everyone; one small RequestBlob could make the server
  send the same avatar thousands of times; and a temporary channel could take a regular channel's ID
  and delete it when it emptied.
- **Editing a channel's ACL no longer changes its subchannels' permissions** by deleting the groups
  they refer to, and an ACL naming a missing group no longer crashes the server. From upstream PR 7471.
- **Voice is no longer garbled between threads.** Every UDP thread encrypted into one shared buffer,
  so two sending at once could send a user someone else's ciphertext, or write into freed memory.
- **A leaving user's streams are forgotten under the lock**, closing a race with the thread that
  relays video.
- **User and channel names**: punctuation such as `!"#$%&'*+,/:;<` is refused again by the default
  patterns, letters such as é or ü are accepted again, and patterns set over Ice match whole names.
  From upstream PRs 7521 and 7386.
- **Denying Enter on the root channel works** for connecting users. From upstream PR 7297.
- **Registered users with a certificate can log in to a password-protected server**, and SuperUser
  can only log in with its password. From upstream PR 7504.
- **Ice calls on a stopped virtual server no longer crash the whole process** (upstream PR 7487), and
  a virtual server without a usable certificate refuses to start instead of running unable to accept
  anyone (upstream PR 7483).
- **`--set-su-pw` works on a fresh database.** It was a silent no-op until the server had run once.
- **Generated SuperUser passwords use the whole alphabet**; the last character was never picked.

### Server image

- **The server image is on Docker Hub**, public, as
  [`mcnugit/mumble-video-server`](https://hub.docker.com/r/mcnugit/mumble-video-server). This is its
  first release there, tagged `v1.11.0` and `latest`; `dev-latest` follows `main`.
- **It is a drop-in for the official `mumblevoip/mumble-server` image**: the same `/data` volume, ports,
  `MUMBLE_CONFIG_*` variables, `/run/secrets` files and `PUID`/`PGID`, so a run line or compose file
  written for that image works with only the image name changed. CI checks the documented usages
  before every push. Rootless hosts that bind-mount their data should run it with `PUID=0`, as
  `scripts/deploy-server.sh` does.

### For developers

- **Builds with GCC 16 and mingw-w64 13**, on Fedora 44 images. Windows builds libvpx 1.17.0 and
  OpenSSL 3.5.10 from source.

## 1.10.1 (2026-11-11)

### Security

- **A server, or anyone able to forge its packets, could crash the desktop client or corrupt its
  memory.** An audio packet larger than 1024 bytes was decrypted into a 1024-byte buffer before
  anything checked its size or that it was genuine, so doing it needed no key. Every release from
  1.7.0 to 1.10.0 is affected; the mobile clients were not. Oversized audio packets are now dropped
  before they are decrypted. See
  [GHSA-57w8-4vhq-v3ff](https://github.com/Calegix-net/mumble-video/security/advisories/GHSA-57w8-4vhq-v3ff),
  reported by Acbn-Nick.
- **Someone sending video can no longer make a viewer hold unbounded memory.** Decoders refuse a
  picture larger than a 4K surface before allocating for it, JPEG tiles are measured from their header
  before they are decoded, the frames waiting for the decode thread and the units waiting for the
  window are both capped, and the per-stream loss counters are capped and cleared when a user leaves.
- **Re-synchronising a video stream no longer forgets which packets it has already seen.** The replay
  window was emptied on every resync, which let an old packet through once afterwards.

### Screen sharing

- **About 180 ms less delay between your screen changing and someone else seeing it.** The receiver
  used to hold every frame for a fixed 200 ms, which is room for a lost piece of a frame to be re-sent
  before that frame was due — paid on every frame of every share whether anything had been lost or not.
  It is now measured instead: on a good connection the hold drops to about 20 ms, and when the
  connection is actually losing data it goes back to the full 200 ms, which is what keeps the picture
  smooth rather than stuttering. Measured on the benchmark rig: 200 ms down to 20 ms on an unimpaired
  link for VP9 and 21 ms for hardware H.264, and at 2 % packet loss the worst stutter *improved* from
  63 ms to 36 ms.
- **Sharper, cheaper VP9 pictures.** The receiver's colour conversion now goes through libswscale with
  bit-exact rounding instead of a hand-written loop. Measured on the benchmark rig, receiver CPU for a
  1080p30 VP9 share falls from 41 % to 33 % on a good connection and from 42 % to 36 % at 2 % packet
  loss, and the picture is more accurate as well: 48.4 dB against 47.2 dB for a whole 1080p30 share,
  and 49.6 dB against 47.5 dB measuring the conversion alone on a still frame. Nothing about the
  picture you send changed; this is the cost of displaying one.
- **The screen-share picker's three options are now actually exclusive.** On Linux, "whole screen",
  "a window" and "a region" were three independent buttons: picking one did not unpick the others.
- **"Show my cursor" works.** The Windows capture path accepted the setting and ignored it, so the
  cursor was always sent.
- **A share that stops and starts again tells you whose it was.** The message naming a stale stream
  had no name in it.
- **A server without video support says so, once.** Rather than leaving the video controls greyed out
  with no explanation, the client logs one line per connection and the disabled menu entries explain
  themselves in their tooltips.

### The video window

- **The volume slider follows the pointer.** Pressing anywhere on a stream's volume slider now sets
  the level there and starts dragging, instead of stepping towards the pointer a page at a time. The
  level is also announced to screen readers.
- **The video window has a menu entry.** It could be closed and then only reopened by starting a
  share; `Configure → Video window` toggles it, and it is in the window's own right-click menu with
  the other docks.
- **The Video Wizard is back in the Configure menu**, where it was being removed each time the menu
  opened.
- **Hovering a tile no longer fights with dragging its volume slider.**

### Reliability

- **A stream that never receives its first keyframe now says so in the logs** instead of reporting the
  same thing a healthy stream reports.
- **A replacement stream resets the H.264 decoder**, rather than feeding a new stream's frames to a
  decoder still holding the old one's reference frames.
- **Frames claiming to start somewhere other than the origin are refused** on the VP8 and VP9 paths,
  where only one tile per frame is possible by construction.
- **Retransmission attempts are spent only on requests that were sent.** A request that was built and
  then dropped — because the message was full — used up one of the unit's three attempts anyway, so
  under load units gave up after fewer real attempts than intended. The per-second request budget also
  rose from 30 to 60, the old figure having been justified by a limit that does not apply.
- **The UDP buffer warning reports the size the socket actually has**, not the size that was asked
  for; on Linux the kernel reports double what it gives you, so the warning was wrong by a factor of
  two in both the client and the server.
- **A video key that cannot be derived is now logged** by both ends. It meant video was silently off
  for a whole connection with nothing saying why.

### For developers

- **`docs/ARCHITECTURE.md`** — a guided tour from capture to encode to network to decode to render,
  the threading model, and where the video code touches upstream Mumble.
- **`docs/CONTRIBUTING.md`** — how to build, test, benchmark and add a feature.
- **Fuzz targets for every part of the client that reads bytes off the network** — the reassembler,
  the video crypt state, the media demultiplexer and the whole receive path — in
  `src/mumble-core/fuzz`. They build as corpus replayers on every build and run under `ctest`; with
  clang and `-DMUMBLE_CORE_FUZZERS=ON` the same sources become libFuzzer fuzzers with address
  sanitizer. The server's own video parsing is not covered yet, and `docs/CONTRIBUTING.md` says so.
- **Ten new unit tests** across the slider, the grid, the reassembler's attempt accounting and the
  colour conversion, which now exercises the real libswscale path rather than only the fallback.
- **A build directory is no longer tracked.** 80.8 MB of build output had been committed.
- **Frame dumping for measurement.** With `MUMBLE_VIDEO_DUMP_TX` and `MUMBLE_VIDEO_DUMP_RX` set, both
  ends write the frames they encode and decode as PNGs named by the sender's frame number, so a
  quality metric can compare exactly the right pair.
- **Paint delay is measured and reported** in the video statistics, against a windowed arrival floor
  rather than the capture timestamp, which is not a wall clock and never was.
- **A benchmark rig, in the repository** at `scripts/benchmark`. It builds a server and two clients
  from nothing, shares a scrolling test pattern between them, and reports CPU, memory, frame rate,
  bitrate, glass-to-glass delay and picture quality (VMAF, PSNR, SSIM) with the link clean and with
  packet loss, delay and a bandwidth cap applied. Every number in this changelog came out of it. It
  also profiles either end with `perf` and soaks for as long as you ask, fitting a memory slope per
  process; a 90-minute soak of a 1080p30 VP9 share holds flat to within 0.1 MB/hour.
- **Performance budgets in CI.** A GitHub Actions workflow runs the rig and fails the build if paint
  delay, CPU, memory or frame rate cross the thresholds in `scripts/benchmark/budgets.json`.

## 1.10.0 — 2026-10-14

See the [1.10.0 release notes](https://github.com/Calegix-net/mumble-video/releases/tag/v1.10.0).
The commits merged to `main` after that tag and before this changelog existed were: keeping the screen
awake while video is streaming; refusing chat pictures that would exhaust memory; ignoring `mumble://`
links that arrive while quitting; reading certificates saved by an OpenSSL 1.x Mumble; global
shortcuts on Wayland through the desktop portal; moving the flatpak to the KDE 6.11 runtime; making
channel joins by double-click deliberate; dragging a popped-out video window by its picture; showing
who is watching your tiles without hovering; sending screen shares at their configured frame rate;
restarting a running camera when its settings change; region sharing and hiding others' video; and
building the server with Ice.

## Earlier releases

| Version | Date |
| --- | --- |
| [1.9.1](https://github.com/Calegix-net/mumble-video/releases/tag/v1.9.1) | 2026-10-11 |
| [1.9.0](https://github.com/Calegix-net/mumble-video/releases/tag/v1.9.0) | 2026-10-11 |
| [1.8.2](https://github.com/Calegix-net/mumble-video/releases/tag/v1.8.2) | 2026-09-15 |
| [1.8.1](https://github.com/Calegix-net/mumble-video/releases/tag/v1.8.1) | 2026-09-08 |
| [1.8.0](https://github.com/Calegix-net/mumble-video/releases/tag/v1.8.0) | 2026-08-19 |
| [1.7.1](https://github.com/Calegix-net/mumble-video/releases/tag/v1.7.1) | 2026-08-06 |
| [1.7.0](https://github.com/Calegix-net/mumble-video/releases/tag/v1.7.0) | 2026-08-04 |
