/* m2inj.c as a function of the one payload (ps5fg.c), with its game-version check hook (M2INJ_VERIFY) */
#define M2INJ_VERIFY one_verify_game /* ps5fg.c (checks.inc): the game-version check before any write */
#define M2INJ_PATCH one_patch_game   /* ps5fg.c (patches.inc): the game patches switched on, before the check */
#define M2INJ_LOG one_log_line       /* ps5fg.c: m2inj's lines in the loader log too (players read that file) */
#define main m2inj_main
int m2inj_main(void);
#include "m2inj.c"
