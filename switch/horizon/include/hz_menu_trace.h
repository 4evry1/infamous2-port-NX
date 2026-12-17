#pragma once
#ifdef __cplusplus
extern "C" {
#endif
enum hz_menu_stage { HZ_MENU_READ, HZ_MENU_MAP, HZ_MENU_TICK, HZ_MENU_INDEX, HZ_MENU_WIDGET };
extern int hz_menu_enabled;
void hz_menu_configure(const char *setting);
int hz_menu_active(void);
int hz_menu_read(unsigned port, unsigned pc, unsigned ly, unsigned digital);
int hz_menu_mark(enum hz_menu_stage stage, unsigned pc, unsigned object, unsigned a, unsigned b);
#ifdef __cplusplus
}
#endif
