// player.h — URL playback/control interface used by the app and web UI.
#ifndef PS4CAST_PLAYER_H
#define PS4CAST_PLAYER_H

#include "gfx.h"

// The web UI uploads into a fixed app-owned file and queues this private URL.
// Keeping the filesystem path out of HTTP input prevents arbitrary file reads.
#define PLAYER_LOCAL_UPLOAD_URL  "ps4cast-local://upload"
#define PLAYER_LOCAL_UPLOAD_PATH "/data/ps4cast_upload.bin"

int  player_init(void);              // initialize playback backend; 0 ok
// Opening runs on the player's opener worker, never on the render thread (it
// can take tens of seconds). Main thread only: requests are latest-wins -- a
// newer play/stop cancels the one in flight and replaces a queued one.
void player_play_async(const char *spec); // queue stop+open of "url|Referer=..&Type=hls"
void player_stop(void);              // queue a stop (cancels an in-flight open)
int  player_opening(void);           // 1 while a play/stop is queued or executing
int  player_poll_open(int *rc);      // 1 once when the newest play finished; *rc 0 = playing
const char *player_current_spec(void); // spec (options intact) the pipeline was opened from; read while !player_opening()
int  player_shutdown(void);          // app exit: cancel, join the worker, tear down; -1 = worker wedged
int  player_is_active(void);         // 1 while playback is active (post-buffer); 1 while a play is opening
int  player_started(void);           // 1 from Start until Stop (drives the pump), incl. while opening
int  player_is_live(void);           // 1 if the current source is a live stream
int  player_is_local(void);          // 1 while the uploaded local file is open
int  player_render(Gfx *g);          // blit newest video frame to g; 1 if drawn
unsigned player_present_generation(void); // changes once per newly shown video frame
void player_request_bar_clear(void); // call when an overlay draws over the letterbox bars (prevents ghosting)
const char *player_status(void);     // short human-readable status line
void player_stage(const char **out); // current player_play stage, for the hang log
const char *player_error_code(void); // stable web-UI error category, empty when clear
const char *player_error_message(void); // actionable user-facing detail
void player_clear_error(void);       // dismiss the current playback error
void player_debug(char *out, int len); // live playback debug state (one line)

// Transport controls (safe to call from the http thread: they set flags the
// render loop applies).
void player_pause(int paused);       // 1 = pause, 0 = resume
int  player_is_paused(void);
int  player_can_seek(void);        // current source has a finite, seekable timeline
void player_seek(double seconds);    // absolute position in seconds
void player_seek_relative(double delta); // relative; accumulates across rapid presses
void player_progress(double *cur, double *dur); // current/total seconds
void player_set_startup_headstart(int on); // next play buffers audio/video before starting
void player_interrupt(void);         // unblock a stuck read so Stop/cast works
void player_set_hw(int on);          // runtime hardware-decode on/off (A/B testing)
int  player_hw_enabled(void);        // current hardware-decode toggle state
int  player_buffering(void);         // 1 = playing but waiting on data (stalled)
int  player_buffer_pct(void);        // read-ahead buffer level, 0-100
uint64_t player_rx_total(void);      // total network bytes pulled (active source)
void player_set_avsync(int ms);      // +ms delays video (video-ahead), -ms advances it
int  player_get_avsync(void);        // current A/V sync trim, ms
int  player_video_info(int *w, int *h, int *hw); // presented size + HW decode; 0 before the first frame

// Audio tracks: the stream's audio streams (MKV/MP4/TS languages) or, for HLS
// with separate audio, its renditions. Any thread.
#define PLAYER_MAX_AUDIO 16
typedef struct { int id; char label[72]; char lang[16]; } PlayerAudioTrack;
int  player_audio_tracks(PlayerAudioTrack *out, int max, int *cur); // count; *cur = playing id (-1)
// Switch to track `id`: reopens at the current position (a codec change such
// as AAC -> AC-3 needs a new decoder anyway). 0 = switching, -1 = unknown id,
// already playing, or nothing is playing. The choice sticks to this source.
int  player_select_audio(int id);
// Preferred audio language for newly opened sources (any ISO 639 form or a
// name, "" = the stream's default). Settings -> Audio language.
void player_set_audio_lang(const char *lang);
const char *player_audio_lang(void);

// Live playback telemetry for the on-screen stats overlay.
typedef struct {
    int    hw;            // 1 = hardware H.264 decode, 0 = software
    int    hls;           // 1 = HLS source
    int    segDemux;      // 1 = HLS segment-demux path
    int    w, h;          // source resolution
    long   frames;        // decoded video frames
    long   drops;         // dropped frames
    double bitrateMbps;   // stream bitrate estimate (Mbps)
    double aheadSec;      // buffered seconds ahead of playback
    int    bufPct;        // read-ahead buffer fill, 0-100
    int    lan;           // source is on the LAN
    char   codec[24];     // codec / decoder label
} PlayerStats;
void player_stats(PlayerStats *s);

#endif
