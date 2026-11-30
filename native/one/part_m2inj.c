/* m2inj.c as a function of the one payload (gta6fg.c), with its game-version check hook (M2INJ_VERIFY) */
#define M2INJ_VERIFY one_verify_game /* gta6fg.c (checks.inc): the game-version check before any write */
#define WAIT_LAUNCH_S 0              /* no limit: gta6fg.c stays running and calls this for every launch */
#define main m2inj_main
int m2inj_main(void);
#include "m2inj.c"
