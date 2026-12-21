# Changelog

## Unreleased

- **Hour-long videos play without stopping to rebuffer.** A 93-minute VHS recording (712x480
  H.264) stopped for "Buffering..." every 5 s or so on the Wii, with the download well ahead. The
  decode loop read one packet a pass. A pass that decodes a video frame takes 20-30 ms, and 30 fps
  video with AAC audio needs ~77 packets a second, so the reads fell behind and the audio ran dry.
  It now reads up to 64 packets before decoding each frame. Long MP4s (the compact index, so any
  over ~45 min) also read ahead into the packet queues, about 25 s of sound for an SD derivative.
  After a real network stall, playback waits for 6 s of read-ahead before going on, so a link
  slower than the video pauses now and then instead of stuttering. Dolphin with the CPU at 60%
  showed the hardware's pattern before (16 rebuffers in 3 min) and none after, on two tapes
  (93 and 104 min), and none at 50% with a seek to the middle. The progress log adds the read-ahead
  (`ahead`) and the download rate (`net`): IA's SD derivatives need about 105 KB/s.
- **A download that stalls or crawls partway goes on from where it stopped.** Some archive.org
  storage nodes slow a response to a trickle part-way through (16 KB every 0.5-2 s, sometimes
  nothing for 10-25 s). On the node holding a 78-minute 3.1 Mbps tape, a third of 512 KB Range
  requests did, taking 17-75 s, while a new request for the same bytes came back in about 1.4 s.
  The video needs its chunks in order, so every slow one emptied the read-ahead and the Wii played
  76 s of the tape in about 200 s. A media chunk now continues on a new connection, asking for just
  the rest of its range and keeping what arrived, when it gets no byte for 3 s or arrives at under
  a third of the best rate of the last 10 s (over 2 s; rates count the responses sharing the link,
  so a link slow for everything is left alone). The answer must be exactly that rest, or the chunk
  is fetched again. A connection dropped mid-chunk is continued the same way. The progress log
  counts these (`stalls`). `tests/test_http_stall.c` runs a local server that stalls, trickles and
  drops responses.
- **Files with long names play.** File names were cut at 191 characters, so a TV recording named
  for every show on the tape got a URL to a file that didn't exist ("Couldn't open the file
  (network)"). Names up to 319 characters are kept whole, and longer ones are left out instead of
  truncated.
- **WiiConnect24 is paused while the channel runs.** With WiiConnect24 on, the Wii sends and
  downloads in the background every few minutes, which slows the network and the NAND. The
  channel pauses its scheduler at start-up and resumes it on every way out (HOME, Reset, power).
- **Wi-Fi roaming is off while the channel runs.** IOS's Wi-Fi driver scans for a better access
  point about every 10 s while connected, and each scan stalls the connection (streams stutter,
  downloads slow). On Wi-Fi the channel turns the driver's roaming off over `/dev/wl0` and checks
  every 5 s that it stays off, since the driver turns it back on when it reconnects. A wired
  connection is left alone. Both come from melee-wii's `wifi.c`.
- The build needs libogc 3.1.0.

## 1.1.1 (2026-10-18)

- **Images that never opened now load.** iiif.archive.org answers 400 when an image is already
  smaller than the viewer's 1024x1024 box, and for some photos it never answers at all (the
  "full/max" fallback hung too), so the viewer showed "Loading page..." until the request timed out
  and then nothing. A refused or failed IIIF request (now given 30 s) falls back to the original
  file, which the decoder shrinks if needed. Example: the Internet Archive Headquarters press photos.
- A long results title (a search like "internet archive headquarters" in Images) ran under the
  "Search Images" button; it now stops short of it with "...".
- New autotest scripts: audio player, Collections, image viewer, and this fallback.

## 1.1.0 (2026-10-18)

- **Hours-long videos play.** FFmpeg's sample index for a 3.5 h recording (~1M samples) needs ~60 MB,
  more than the Wii has, so such a video froze at 0:00 and never started. MP4s with a big `moov`
  (over 6 MB) are now indexed by `src/media/mp4idx.c` at ~12 bytes a sample (12.7 MB for that
  video) and fed straight to the H.264/AAC decoders. Smaller files still use FFmpeg's demuxer.
- **Ogg videos play at full frame rate.** The decoder took packets in file order, but Ogg files
  interleave loosely (video up to ~1 s ahead of its audio, or audio ~0.4 s ahead of its video), so
  the short frame queue overflowed (dropped frames, brief audio gaps) or video waited behind audio
  (late frames): about 25 of 30 fps on hardware. Each stream now reads ahead into its own packet
  queue (up to 4 MB) and is decoded when it needs data. A 1985 CBS recording now shows 29.97 fps
  with no drops in Dolphin; H.264/AAC MP4s lose no frames either. (Low counts on some Ogg files are
  the file itself: Theora stores a repeated frame as an empty packet.)
- **The app stays smooth during SD (720x480) H.264 video.** The decode thread ran above the UI, so
  the UI waited on every frame decode: on hardware it dropped to ~15 fps (pointer and controls lagged)
  and skipped half the video frames it should have shown. Video decoding now runs below the UI.
  The decode loop also took only one audio frame per video frame (21 ms of sound per 33 ms frame),
  which starved the audio, and with it the clock, whenever video wasn't ahead; audio now fills its
  buffer first. Dolphin with the CPU at 50%: UI 18 → 60 fps, video shown 13 → 25-30 fps; at 35% the
  clock no longer slips (6.6 s per 10 s before).
- If audio never arrives, the picture no longer stays frozen at 0:00: after 8 s of video with no
  audio output the player runs on the video clock.
- Of equally ranked video files, the lower-bitrate one is chosen; the item page warns above
  1500 kbit/s ("high bitrate, may buffer").
- The progress log now ends with the heap in use, and the player logs index size and failed
  allocations; a video frame that cannot be allocated is skipped and logged.
- "Reading the video index (N MB)..." shows while a big index loads.
- **Back is a button; B is for scrolling.** As in the Wii's Internet Channel, holding B and moving
  the pointer drags the results grid, book pages, text and Wayback pages, and B does nothing else
  (a quick tap of B used to mean "back", so the app had to guess). Every screen but home has a Back
  button at the top left; the Wayback page view's "<" goes back through history, then out; the
  viewer and video player have Close.
- **Better search.** Every word must be in the title or creator, and results are sorted by
  popularity, limited to things the channel can open. Before, "night of the living dead" listed
  sermons and "star trek" listed Gunsmoke. If no title matches, it searches all fields and says so.
- **Numbered pages.** Results come 30 to a page with "(-) Prev  Page N of M  Next (+)" at the
  bottom (the - and + buttons work too), up to archive.org's limit of 10,000 results. Before, more
  results loaded only when a card near the end was highlighted, and stopped at 600.
- **Collections** on the home screen: the archive's video, audio, text and image collections, most
  visited first (Community Audio, LibriVox, Live Music Archive, Feature Films...), each opening as a
  list, with a search box for finding one.
- **Back returns to the list as you left it.** Opening a collection from a list replaced that list,
  so Back showed the collection again; each list is now kept (page, scroll and highlighted card).
  A search inside a category opens over its list, and Back returns to the same page of it.
- A new page starts at its top, on its first card (it scrolled to wherever the highlight had been).
- The category search keyboard opens with the words last searched for.
- Searches no longer list the TV News, lending-library and stream-only collections (or those
  inside them, like "CNN (San Francisco)"): none of their items can be opened, so they always
  opened empty. "Television" in Collections now finds the playable Television collection first.
- Collections can open inside collections up to 12 screens deep (8 before; past it, a card did nothing).

## 1.0.0 (2026-10-10)

First public release. Source is MIT; binaries are GPL-2.0 (they link NetSurf).

- Browse archive.org: search, collections and item pages.
- Audio and old-time radio with playlists and background play.
- Video: MPEG-4, H.264 and Theora over HTTPS range requests.
- Books: page images or text mode, category search; images viewer (IIIF).
- Wayback Machine viewer (NetSurf): snapshots by year, calendar, forms, zoom.
- Wii Remote, GameCube controller and USB keyboard input; 4:3 and 16:9.

Verified on a Wii running System Menu 4.3U and in Dolphin. Not yet tested: vWii (Wii U) and
other System Menu regions.

Notes:
- Wayback Machine requests are rate limited by web.archive.org (HTTP 429); the app waits and
  retries, and the limit shows in the overlay.
