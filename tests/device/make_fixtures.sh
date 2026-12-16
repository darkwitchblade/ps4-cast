#!/usr/bin/env bash
# Generate the HLS fixtures the device robustness suite plays. Deterministic and
# offline: no public test stream can change or vanish under the tests.
#   ts/       2-min 720p H.264+AAC, 6s MPEG-TS segments, VOD
#   fmp4/     fMP4 (EXT-X-MAP) VOD, two variants (480p ~1 Mbps, 1080p ~5 Mbps)
#   sep/      video-only variant + separate AAC audio rendition (EXT-X-MEDIA)
#   dead/     a valid playlist whose segments all 404 (the "dead channel")
# testsrc2 draws a running clock, so a seek's landing point is visible on the TV.
set -euo pipefail
OUT="${1:-$(cd "$(dirname "$0")" && pwd)/fixtures}"
[ -f "$OUT/.done" ] && { echo "fixtures present: $OUT"; exit 0; }
rm -rf "$OUT"; mkdir -p "$OUT"/{ts,fmp4/480,fmp4/1080,sep/video,sep/audio,dead}
cd "$OUT"
FF="ffmpeg -hide_banner -loglevel error -y"
$FF -f lavfi -i testsrc2=size=1920x1080:rate=25 -f lavfi -i "sine=frequency=880:sample_rate=48000" \
    -t 120 -c:v libx264 -preset ultrafast -g 50 -keyint_min 50 -sc_threshold 0 -pix_fmt yuv420p \
    -c:a aac -b:a 128k -shortest base.mp4
HLS="-f hls -hls_time 6 -hls_playlist_type vod"
$FF -i base.mp4 -vf scale=1280:720 -c:v libx264 -preset ultrafast -b:v 2500k -g 50 -sc_threshold 0 -c:a copy \
    $HLS -hls_segment_filename ts/seg%03d.ts ts/index.m3u8
for v in "480 854 1000k" "1080 1920 5000k"; do set -- $v
  $FF -i base.mp4 -vf scale=$2:$1 -c:v libx264 -preset ultrafast -b:v $3 -g 50 -sc_threshold 0 -c:a copy \
      $HLS -hls_segment_type fmp4 -hls_fmp4_init_filename init.mp4 \
      -hls_segment_filename fmp4/$1/seg%03d.m4s fmp4/$1/index.m3u8
done
cat > fmp4/master.m3u8 <<'M'
#EXTM3U
#EXT-X-VERSION:7
#EXT-X-STREAM-INF:BANDWIDTH=1200000,RESOLUTION=854x480,CODECS="avc1.42c01e,mp4a.40.2"
480/index.m3u8
#EXT-X-STREAM-INF:BANDWIDTH=5500000,RESOLUTION=1920x1080,CODECS="avc1.42c028,mp4a.40.2"
1080/index.m3u8
M
$FF -i base.mp4 -an -vf scale=1280:720 -c:v libx264 -preset ultrafast -b:v 2500k -g 50 -sc_threshold 0 \
    $HLS -hls_segment_filename sep/video/seg%03d.ts sep/video/index.m3u8
$FF -i base.mp4 -vn -c:a copy $HLS -hls_segment_filename sep/audio/seg%03d.ts sep/audio/index.m3u8
cat > sep/master.m3u8 <<'M'
#EXTM3U
#EXT-X-VERSION:4
#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID="aud",NAME="English",LANGUAGE="en",DEFAULT=YES,AUTOSELECT=YES,URI="audio/index.m3u8"
#EXT-X-STREAM-INF:BANDWIDTH=2700000,RESOLUTION=1280x720,CODECS="avc1.42c01f,mp4a.40.2",AUDIO="aud"
video/index.m3u8
M
sed 's/seg\([0-9]*\)\.ts/missing\1.ts/' ts/index.m3u8 > dead/index.m3u8
cat > blob-page.html <<'H'
<!doctype html><meta charset="utf-8"><title>blob: player fixture</title>
<!-- The video element ends up with a blob: src (hls.js feeds a MediaSource),
     exactly what a "can't cast this site" page looks like. The resolver must
     find /ts/index.m3u8 behind it. -->
<video id="v" controls muted playsinline width="640"></video>
<script src="https://cdn.jsdelivr.net/npm/hls.js@1/dist/hls.min.js"></script>
<script>
  const v = document.getElementById("v");
  document.addEventListener("click", () => {
    const h = new Hls(); h.loadSource("/ts/index.m3u8"); h.attachMedia(v); v.play().catch(() => {});
  }, { once: true });
</script>
<button class="vjs-big-play-button">Play</button>
H

# DASH (fMP4, separate audio set): $Number$ template with two video bitrates, and
# a SegmentTimeline variant. Played via the Mac page resolver's DASH->HLS bridge.
mkdir -p dash/num dash/tl
$FF -f lavfi -i testsrc2=size=1280x720:rate=25 -f lavfi -i "sine=frequency=660:sample_rate=48000" -t 60 \
    -map 0:v -map 0:v -map 1:a -c:v libx264 -preset ultrafast -g 50 -sc_threshold 0 -pix_fmt yuv420p \
    -filter:v:0 scale=854:480 -b:v:0 1000k -filter:v:1 scale=1280:720 -b:v:1 2500k -c:a aac -b:a 128k \
    -f dash -seg_duration 4 -use_template 1 -use_timeline 0 -adaptation_sets "id=0,streams=v id=1,streams=a" dash/num/manifest.mpd
$FF -f lavfi -i testsrc2=size=1280x720:rate=25 -f lavfi -i "sine=frequency=660:sample_rate=48000" -t 60 \
    -map 0:v -map 1:a -c:v libx264 -preset ultrafast -g 50 -sc_threshold 0 -pix_fmt yuv420p -c:a aac -b:a 128k \
    -f dash -seg_duration 4 -use_template 1 -use_timeline 1 -adaptation_sets "id=0,streams=v id=1,streams=a" dash/tl/manifest.mpd
# Segments cut MID-GOP (keyframe every 4s, segment every 6s), as many IPTV
# restreams are: most segments start on a non-key frame. Exposes any decoder
# reset at segment boundaries as a visible glitch every 6s.
mkdir -p gop
$FF -f lavfi -i testsrc2=size=1280x720:rate=25 -f lavfi -i "sine=frequency=440:sample_rate=48000" -t 120 \
    -c:v libx264 -preset ultrafast -b:v 2500k -g 100 -keyint_min 100 -sc_threshold 0 -pix_fmt yuv420p \
    -c:a aac -b:a 128k -f segment -segment_time 6 -break_non_keyframes 1 -segment_format mpegts \
    -segment_list gop/index.m3u8 -segment_list_type m3u8 -segment_list_flags +live gop/seg%03d.ts
grep -q ENDLIST gop/index.m3u8 || echo "#EXT-X-ENDLIST" >> gop/index.m3u8
rm -f base.mp4
touch .done
echo "fixtures ready: $OUT ($(du -sh . | cut -f1))"
