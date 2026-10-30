// SPDX-License-Identifier: GPL-2.0
/*
 * Debug aid for bringing up boards without a UART: from setup_arch() on,
 * mirror the kernel log into the ramoops console zone in the
 * persistent_ram format. After a hang and a warm reset, the kernel that
 * boots next shows it as /sys/fs/pstore/console-ramoops-0.
 *
 * The zone is given on the command line as
 * early_ramoops=<console zone address>,<zone size>; its memory must be in
 * the linear map, or is mapped through the fixmap (first 256K).
 */

#include <linux/console.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/memblock.h>
#include <linux/string.h>
#include <linux/sizes.h>
#include <asm/cacheflush.h>
#include <asm/early_ioremap.h>
#include <asm/memory.h>

#define PERSISTENT_RAM_SIG	0x43474244	/* DBGC */

struct early_ramoops_buffer {
	u32 sig;
	u32 start;
	u32 size;
	u8 data[0];
};

static phys_addr_t early_ramoops_phys __initdata;
static size_t early_ramoops_len __initdata;
static struct early_ramoops_buffer *erb;
static size_t erb_size;

static int __init early_ramoops_param(char *p)
{
	char *end;

	early_ramoops_phys = memparse(p, &end);
	if (*end == ',')
		early_ramoops_len = memparse(end + 1, &end);
	return 0;
}
early_param("early_ramoops", early_ramoops_param);

static void early_ramoops_write(struct console *con, const char *s,
				unsigned int n)
{
	while (n) {
		size_t c = min_t(size_t, n, erb_size - erb->start);

		memcpy(&erb->data[erb->start], s, c);
		__flush_dcache_area(&erb->data[erb->start], c);
		erb->start += c;
		if (erb->size < erb_size)
			erb->size = min_t(size_t, erb->size + c, erb_size);
		if (erb->start == erb_size)
			erb->start = 0;
		__flush_dcache_area(erb, sizeof(*erb));
		s += c;
		n -= c;
	}
}

static struct console early_ramoops_console = {
	.name	= "eramoops",
	.write	= early_ramoops_write,
	/*
	 * CON_ENABLED: the LK passes console=ttyHSL0, and register_console()
	 * drops consoles that are neither preferred nor already enabled.
	 */
	.flags	= CON_PRINTBUFFER | CON_ANYTIME | CON_ENABLED,
	.index	= -1,
};

/* Called from setup_arch() right after paging_init() */
void __init early_ramoops_log_init(void)
{
	if (!early_ramoops_phys || early_ramoops_len <= sizeof(*erb))
		return;
	if (memblock_is_map_memory(early_ramoops_phys)) {
		erb = phys_to_virt(early_ramoops_phys);
	} else {
		/*
		 * no-map and "removed-dma-pool" regions are not in the linear
		 * map; a fixmap slot holds at most 256K, which is plenty for
		 * the early log.
		 */
		early_ramoops_len = min_t(size_t, early_ramoops_len, SZ_256K);
		erb = early_memremap(early_ramoops_phys, early_ramoops_len);
		if (!erb)
			return;
	}
	erb_size = early_ramoops_len - sizeof(*erb);
	erb->sig = PERSISTENT_RAM_SIG;
	erb->start = 0;
	erb->size = 0;
	__flush_dcache_area(erb, sizeof(*erb));
	register_console(&early_ramoops_console);
}
