/* Who may talk to the car, and when (Hosyond 4.3 board). The board starts disconnected, also after a crash, and stays so
   until the user taps. A car's protocol is fixed by the car picked on the Car page: never an automatic search. Requests are
   spaced out, every answer is judged (car_guard.h), and the first real trouble ends the connection until the next tap. */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CAR_MAX 5

typedef enum { CL_OFF, CL_TEST, CL_ON } cl_mode_t;

void        car_link_init(void);
cl_mode_t   car_link_mode(void);
static inline bool car_link_active(void) { return car_link_mode() != CL_OFF; }

/* the cars (CONFIG_OCM_CARS) and the picked one */
int         car_link_count(void);
const char *car_link_name(int i);
int         car_link_car(void);                 /* -1: none picked yet */
char        car_link_proto(void);               /* the ELM327 protocol digit of the picked car */
void        car_link_pick(int i);               /* ignored while connected */
bool        car_link_passed(void);              /* the saved adapter passed the test on this car */

/* the user's taps (LVGL task) */
void        car_link_start(bool test);
void        car_link_stop(void);                /* Disconnect: drops the Bluetooth link at once */

/* the OBD task */
void        car_link_wait_turn(void);           /* spaces out the requests */
void        car_link_begin(void);               /* the link is up: gentle pace from now */
void        car_link_answer(const char *cmd, const char *resp, bool timed_out);    /* may end the connection */
void        car_link_fail(const char *why);     /* ends it, with the reason on the screen (any task) */
void        car_link_test_passed(void);
void        car_link_say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void        car_link_text(char *out, size_t n);
int         car_link_result(void);              /* the last try: 0 none, 1 good, -1 stopped */
void        car_link_tick(void);                /* time limits; closes the link after a failure */
