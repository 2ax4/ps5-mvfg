/* gamectl.c - close or start the game from the ELF loader, for unattended testing (2026-11-30).
 * Two builds of this file: gameclose.elf (-DGAMECTL_CLOSE) and gamelaunch.elf.
 *   gameclose.elf   if the game (PPSA38500) is the running big app, asks the shell to kill it (sceLncUtilKillApp) and
 *                   waits until its process is gone;
 *   gamelaunch.elf  asks the shell to start the game for the foreground user (sceLncUtilLaunchApp), as the home
 *                   screen does.
 * Each prints what it did and exits; nothing stays resident. */
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define TITLE_ID "PPSA38500"
typedef struct {
    uint32_t size;
    int32_t user_id;
    uint32_t app_opt;
    uint64_t crash_report;
    uint64_t check_flag;
} lnc_app_param_t;

int main(void) {
    void *h = dlopen("libSceSystemService.sprx", RTLD_NOW | RTLD_GLOBAL);
    void *u = dlopen("libSceUserService.sprx", RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        printf("gamectl: libSceSystemService not available\n");
        return 1;
    }
    uint32_t (*big_app)(void) = (uint32_t (*)(void))dlsym(h, "sceLncUtilGetAppIdOfRunningBigApp");
    int (*title_of)(uint32_t, char *) = (int (*)(uint32_t, char *))dlsym(h, "sceLncUtilGetAppTitleId");
    char title[32];
    memset(title, 0, sizeof(title));
    const uint32_t id = big_app ? big_app() : 0;
    const int running = id != 0 && id != 0xffffffffu && title_of && title_of(id, title) == 0;
    printf("gamectl: running big app id %#x title \"%s\"\n", id, running ? title : "");
#ifdef GAMECTL_CLOSE
    (void)u;
    if (!running || strncmp(title, TITLE_ID, 9) != 0) {
        printf("gamectl: the game is not running - nothing to close\n");
        return 0;
    }
    int (*kill_app)(uint32_t) = (int (*)(uint32_t))dlsym(h, "sceLncUtilKillApp");
    if (!kill_app) {
        printf("gamectl: sceLncUtilKillApp not available\n");
        return 1;
    }
    const int rc = kill_app(id);
    printf("gamectl: sceLncUtilKillApp(%#x) = %#x\n", id, (unsigned)rc);
    for (int i = 0; i < 100; i++) { /* up to 20 s */
        const uint32_t now = big_app();
        if (now == 0 || now == 0xffffffffu || now != id) {
            printf("gamectl: closed after %d ms\n", i * 200);
            return 0;
        }
        usleep(200000);
    }
    printf("gamectl: still running after 20 s\n");
    return 1;
#else
    if (running && strncmp(title, TITLE_ID, 9) == 0) {
        printf("gamectl: the game is already running\n");
        return 0;
    }
    int (*launch)(const char *, const char **, lnc_app_param_t *) =
        (int (*)(const char *, const char **, lnc_app_param_t *))dlsym(h, "sceLncUtilLaunchApp");
    int (*user_init)(void *) = u ? (int (*)(void *))dlsym(u, "sceUserServiceInitialize") : NULL;
    int (*fg_user)(int *) = u ? (int (*)(int *))dlsym(u, "sceUserServiceGetForegroundUser") : NULL;
    if (!launch) {
        printf("gamectl: sceLncUtilLaunchApp not available\n");
        return 1;
    }
    int user = -1;
    if (user_init)
        (void)user_init(NULL);
    if (fg_user)
        (void)fg_user(&user);
    lnc_app_param_t prm;
    memset(&prm, 0, sizeof(prm));
    prm.size = sizeof(prm);
    prm.user_id = user;
    const int rc = launch(TITLE_ID, NULL, &prm);
    printf("gamectl: sceLncUtilLaunchApp(" TITLE_ID ", user %d) = %#x\n", user, (unsigned)rc);
    return rc < 0 ? 1 : 0;
#endif
}
