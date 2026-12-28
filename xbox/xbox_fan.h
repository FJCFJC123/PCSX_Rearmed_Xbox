/* Session-only original Xbox fan control. AUTO is distinct from fan off. */
#ifndef XBOX_FAN_H
#define XBOX_FAN_H
#ifdef __cplusplus
extern "C" {
#endif

enum { FAN_AUTO = -10, FAN_UNCERTAIN = -20 };
enum { FAN_OPEN = 1, FAN_LEFT = 2, FAN_RIGHT = 4, FAN_APPLY = 8,
       FAN_CLOSE = 16, FAN_SYSTEM = 32, FAN_HELD = 64 };
typedef struct {
    int open, selected, active, cpu, board, drive, confirm;
    const char *notice;
} xbox_fan_view;

static __inline int xbox_fan_step(int pct, int direction)
{
    int next = pct + 10 * direction;
    return next < FAN_AUTO ? FAN_AUTO : next > 100 ? 100 : next;
}

int xbox_gui_fan_target(void);
void xbox_fan_start(int preset);
void xbox_fan_stop(void);
int xbox_fan_pad(unsigned buttons);
void xbox_fan_disconnect(void);
int xbox_fan_snapshot(xbox_fan_view *view);

#ifdef __cplusplus
}
#endif
#endif
