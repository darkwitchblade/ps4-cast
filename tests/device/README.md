# Device robustness suite

Runs against the real console with deterministic local fixtures (no public
streams). `make_fixtures.sh` builds them with ffmpeg on first run (~12s, 170 MB,
gitignored).

```bash
tests/device/robustness.py                  # everything (~6 min)
tests/device/robustness.py seek_fmp4 dead   # selected tests
tests/device/robustness.py --soak 30        # + 30 minutes of switching/playback
```

| test | checks |
|---|---|
| sanity | TS VOD opens |
| seek_ts / seek_fmp4 / seek_sepaudio | seeks land within one segment and playback continues |
| quality_fmp4 | a two-variant fMP4 title plays its 1080p variant |
| dead | a channel whose segments 404 gives up in <40s, and the next tune works |
| burst | 24 switches at 1.2s, then three normal tunes all play |
| smooth | 20s at ~25 fps with no window under 15 fps |
| pairing | pairing on rejects a tokenless /play; restores pairing off |
| dash_num / dash_timeline | DASH (`$Number$` and SegmentTimeline) plays via the Mac page resolver's DASH→HLS bridge, and seeks |
| page_blob | a page whose player shows a `blob:` URL plays on the TV end to end |
| crashlog | no new HANG / OPENHANG / crash entries during the run |

The DASH and page tests start `tools/page-resolver/server.mjs` themselves (needs Node 22+ and Chrome).
Exit status is the number of failures. The console is found automatically
(`scripts/find-ps4.sh`); the token comes from `$PS4CAST_TOKEN`,
`.ps4cast-token`, or `GET /token`.
