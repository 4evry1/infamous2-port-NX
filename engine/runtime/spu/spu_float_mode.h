#ifndef SPU_FLOAT_MODE_H
#define SPU_FLOAT_MODE_H

/* Preserve the calling worker's mode around native jobs as around lifted jobs. */
unsigned spu_float_mode_enter(void);
void spu_float_mode_leave(unsigned outer);

#endif
