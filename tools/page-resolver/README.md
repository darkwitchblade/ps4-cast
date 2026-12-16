# Page resolver (Mac companion)

Play a web **page** on the TV, not just a direct video link. Many sites show a
`blob:` URL in their player: JavaScript fetches an HLS/DASH stream and feeds it to
a MediaSource, so there is no link to copy. This runs the page in your installed
Chrome (headless, no downloads), presses play, records the stream it fetches and
the headers it needed, and sends it to PS4 Cast.

```bash
node tools/page-resolver/server.mjs                 # keep running; finds the console
node tools/page-resolver/resolve.mjs <page-url>     # one-off: print candidates
```

With the server running, paste any page link into **Cast a link** in the phone
web UI. It announces itself to the console every 30s; the input's placeholder
changes to "A video link, or any page with a video" while it's available.

Requires Node 22+ and Google Chrome. Limits: DRM-protected streams
(Widevine/FairPlay) can't be played; pages behind a login, captcha or heavy bot
checks may never start their player.

**DASH** (`.mpd`) plays through a built-in DASH→HLS bridge: the resolver serves
HLS playlists generated from the MPD, and the console fetches the media segments
straight from the CDN. A `.mpd` link pasted into the web UI goes the same way.
`$Number$`/SegmentTimeline templates and SegmentList are supported; SegmentBase
(sidx-only) and DRM are not. Cookie-gated DASH CDNs may fail, since cookies are
scoped to the resolver's address, not the CDN's.
