/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_MISC_ITE_SIO_H
#define HW_MISC_ITE_SIO_H

/* Both ITE families use port-dependent configuration entry sequences. */
static inline uint8_t ite_sio_next_step(uint16_t port, uint8_t step,
                                        uint8_t value)
{
    const uint8_t key[] = { 0x87, 1, 0x55, port == 0x4e ? 0xaa : 0x55 };

    return step < ARRAY_SIZE(key) && value == key[step] ? step + 1 :
           value == key[0];
}

#endif
