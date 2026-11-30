/* m3b3c.c as a function of the one payload (ps5fg.c); its embedded module = whatever vk.bin the last m3b3 build made
 * (build.sh checks it is the mvfg one). Its lines also go to the loader log (M3B3C_LOG), marked "module:", and its
 * return value is its verdict (0 ok, 1 stopped before the call, 4 module_start failed, 5 no marker, 6 never returned). */
#define M3B3C_LOG one_log_module /* ps5fg.c */
#define main m3b3c_main
int m3b3c_main(void);
#include "m3b3c.c"
