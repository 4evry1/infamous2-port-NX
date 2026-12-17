#pragma once

#ifdef __SWITCH__
#include "ps3emu/hz_light_wake.h"
#endif

static inline void hz_gcm_publish_label(uint32_t address, uint32_t value)
{
    vm_write32(address, value);
#ifdef __SWITCH__
    hz_light_label_published(vm_to_host(address), address - VM_HLE_INJECT_BASE);
#endif
}
