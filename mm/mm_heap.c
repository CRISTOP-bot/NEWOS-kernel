/*
 * Maintainer: Cristopher Borjas <borjascristopher88@gmail.com>
 * Source: kernel/mm/mm_heap.c
 * Description: Kernel heap arena. In the early phase the arena is a static BSS array so
 * Added: 2026-10-17
 */
#include <mm/mm_heap.h>
#include <core/core_printk.h>
#include <iru_string.h>

/* Kernel heap arena. In the early phase the arena is a static BSS array so
 * the heap is available before PMM paging is fully wired; a later phase
 * grows it from PMM frames directly. */

/* Sized for package extraction and the embedded initramfs: binaries and
 * data blobs are copied into tmpfs (kmalloc) at boot, so the arena must
 * hold the full initramfs payload (ports + quake2 pak + doom wad +
 * gnu-coreutils.new + SDK) plus runtime allocations and ELF load buffers. */
#define KHEAP_ARENA_SIZE (128u * 1024u * 1024u)   /* 128 MiB: initramfs copies + runtime */

static u8 kheap_arena[KHEAP_ARENA_SIZE] __attribute__((aligned(4096)));

void kheap_init_early(void)
{
    kheap_init(kheap_arena, KHEAP_ARENA_SIZE);
    pr_info("kheap: %uMiB early arena at %p\n",
            KHEAP_ARENA_SIZE / (1024u * 1024u), kheap_arena);
}