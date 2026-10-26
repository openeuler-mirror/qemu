/*
 * QEMU CSV system stub
 *
 * Copyright: Hygon Info Technologies Ltd. 2022
 *
 * Author:
 *      Jiang Xin <jiangxin@hygon.cn>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

#include "qemu/osdep.h"
#include "exec/hwaddr.h"
#include "sev.h"
#include "csv.h"

int csv3_init(uint32_t policy, int fd, void *state, struct sev_ops *ops)
{
    return 0;
}

int csv3_load_data(uint64_t gpa, uint8_t *ptr, uint64_t len, Error **errp)
{
    g_assert_not_reached();
}

int csv3_launch_encrypt_vmcb(void)
{
    g_assert_not_reached();
}

void csv3_launch_finish_ex(char *host_data)
{
    g_assert_not_reached();
}

void csv3_shared_memory_init(void)
{
    g_assert_not_reached();
}

int csv3_shared_region_dma_map(uint64_t start, uint64_t end)
{
    return 0;
}

void csv3_shared_region_dma_unmap(uint64_t start, uint64_t end)
{

}

void csv3_shared_region_release(uint64_t gpa, uint32_t num_pages)
{

}

int csv3_shared_region_get(uint64_t gpa, uint32_t num_pages)
{
    return 0;
}

void csv3_secure_call_convert_private_to_shared(unsigned long gpa, unsigned long size,
                                                unsigned int smr_size)
{
    g_assert_not_reached();
}

void csv3_secure_call_convert_shared_to_private(unsigned long gpa, unsigned long size,
                                                unsigned int smr_size)
{
    g_assert_not_reached();
}

int csv3_set_guest_private_memory(Error **errp)
{
    g_assert_not_reached();
}
