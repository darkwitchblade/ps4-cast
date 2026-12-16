// waker.h — "auto-open": hold PS4 Cast's port while the app is closed, and open
// the app when a stream is sent to it, then hand the request over.
#ifndef PS4CAST_WAKER_H
#define PS4CAST_WAKER_H
// notify: sceSysUtilSendSystemNotificationWithText; agentUid: the foreground user
// the agent saw at startup (may be anonymous -- only a fallback).
void waker_setup(int (*notify)(int, const char *), int agentUid);
int  waker_fd(void);              // listening socket on :8080, or -1 while the app owns it
void waker_on_readable(void);     // accept and serve one client
void waker_tick(void);            // call about once a second
// Launch PS4 Cast as the signed-in user. 0 on success; writes a status line.
int  waker_launch(char *status, int cap);
#endif
