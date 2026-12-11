/*
 * Maintainer: Cristopher Borjas <borjascristopher88@gmail.com>
 * Source: kernel/process/elf_loader.c
 * Description: ELF64 loader.
 * Added: 2026-10-17
 */
#include <process/proc_elf.h>
#include <core/core.h>
#include <mm/mm_pmm.h>
#include <core/core_printk.h>
#include <iru_string.h>

/* NEWOS profile caps for the validator. Real images carry a handful of
 * program headers (<= 4 in-tree) and one or two PT_LOAD segments; bounding
 * e_phnum keeps the pairwise PT_LOAD overlap audit in elf_validate()
 * trivially O(n^2)-bounded and rejects absurd tables before any mapping
 * work. ELF_PN_XNUM is the e_phnum escape (real count in sh_info[0]) —
 * section headers are not parsed here, so extended-count tables are
 * unsupported and rejected. */
#define ELF_MAX_PHNUM 512u
#define ELF_PN_XNUM   0xffffu

/* ELF64 loader.
 *
 * Static ET_EXEC images only (no shared objects, no dynamic relocations).
 * The kernel scans the program headers, loads each PT_LOAD segment into
 * freshly allocated frames, zero-fills the BSS tail (memsz > filesz) and
 * maps the pages with the permissions derived from p_flags.
 *
 * Supported profile (see docs/abi.md "ELF64 loader profile"): ET_EXEC +
 * ELFCLASS64 + little-endian x86_64, PT_LOAD program headers only. Dynamic
 * objects (ET_DYN) and PT_INTERP binaries are rejected with an explicit
 * reason — NEWOS has no dynamic loader, so silently loading them would only
 * fault later inside the process. PT_TLS is detected and kept loadable with
 * a warning: static musl binaries set their own FS-based TCB via
 * SYS_ARCH_PRCTL, so ignoring the header is safe there, but the message
 * makes the policy visible instead of a silent no-op. */

static void elf_reject(const char *what, const struct elf64_ehdr *eh,
                       const char *reason)
{
    printk("proc: ELF64 reject (%s e_type=%u): %s\n",
           what, (unsigned)eh->e_type, reason);
}

int elf_validate(struct elf_image *img)
{
    if (!img || !img->data || img->size < sizeof(struct elf64_ehdr))
        return -1;

    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)img->data;

    if (eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' ||
        eh->e_ident[2] != 'L' || eh->e_ident[3] != 'F')
        return -1;                     /* not ELF: stay silent, common error */
    if (eh->e_ident[4] != ELFCLASS64 || eh->e_ident[5] != ELFDATA2LSB)
        return -1;                     /* ELF but the wrong class/endianness */
    if (eh->e_ident[6] != EV_CURRENT)
        return -1;                     /* EI_VERSION must match e_version */
    if (eh->e_version != EV_CURRENT)
        return -1;
    if (eh->e_machine != EM_X86_64)
        return -1;
    if (eh->e_type != ET_EXEC) {
        elf_reject("not ET_EXEC", eh,
                   eh->e_type == ET_DYN
                       ? "dynamic/PIE shared objects unsupported - "
                         "static ET_EXEC only"
                       : "unsupported ELF object type - static ET_EXEC only");
        return -1;
    }
    if (eh->e_phentsize != sizeof(struct elf64_phdr) || eh->e_phnum == 0 ||
        eh->e_phnum == ELF_PN_XNUM || eh->e_phnum > ELF_MAX_PHNUM ||
        eh->e_ehsize < sizeof(struct elf64_ehdr))
        return -1;
    if (eh->e_phoff < sizeof(struct elf64_ehdr) || eh->e_phoff > img->size)
        return -1;
    {
        u64 phdr_bytes = (u64)eh->e_phnum * (u64)eh->e_phentsize;
        if (phdr_bytes / eh->e_phentsize != eh->e_phnum)
            return -1;
        if (phdr_bytes > img->size - eh->e_phoff)
            return -1;
    }
    /* Section headers (e_shoff/e_shnum/e_shstrndx) are never parsed by this
     * loader or its in-tree callers, so their bounds are never dereferenced
     * here; ELF_PN_XNUM above is the one place they would have mattered. */

    /* Program-header audit before anything is mapped: PT_INTERP means the
     * image wants a dynamic loader NEWOS does not have (hard reject, we
     * would only crash later inside the process); PT_TLS can be serviced by
     * the program itself (static musl uses SYS_ARCH_PRCTL), so it loads
     * with a visible warning instead of silent magic. PT_LOAD segments get
     * the full bounds audit here (elf_map_segment re-checks defensively):
     * every range test is subtraction-based, so attacker-controlled
     * p_offset/p_filesz/p_vaddr/p_memsz cannot wrap past the checks. */
    int has_interp = 0, has_tls = 0;
    unsigned nloads = 0;
    int entry_in_exec = 0;
    for (unsigned i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)
            (img->data + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type == PT_INTERP) {
            has_interp = 1;
        } else if (ph->p_type == PT_TLS) {
            has_tls = 1;
        }
        if (ph->p_type != PT_LOAD)
            continue;
        nloads++;
        if (ph->p_memsz == 0 || ph->p_filesz > ph->p_memsz) {
            pr_warn("proc: ELF64 seg %u memsz=%llx filesz=%llx inconsistent\n",
                    i, (unsigned long long)ph->p_memsz,
                    (unsigned long long)ph->p_filesz);
            return -1;
        }
        if (ph->p_vaddr < (u64)USER_SPACE_BASE ||
            ph->p_vaddr >= (u64)USER_SPACE_END ||
            ph->p_memsz > (u64)USER_SPACE_END - ph->p_vaddr) {
            pr_warn("proc: ELF64 seg %u vaddr/memsz %llx/%llx out of user range\n",
                    i, (unsigned long long)ph->p_vaddr,
                    (unsigned long long)ph->p_memsz);
            return -1;
        }
        if (ph->p_offset > img->size ||
            ph->p_filesz > img->size - ph->p_offset) {
            pr_warn("proc: ELF64 seg %u file range %llx+%llx exceeds image %lu\n",
                    i, (unsigned long long)ph->p_offset,
                    (unsigned long long)ph->p_filesz,
                    (unsigned long)img->size);
            return -1;
        }
        if ((ph->p_flags & PF_X) && eh->e_entry >= ph->p_vaddr &&
            eh->e_entry - ph->p_vaddr < ph->p_memsz)
            entry_in_exec = 1;
    }
    /* PT_INTERP/PT_TLS detection uses only the stable ELF PT_* numbering,
     * no format assumptions beyond the phdr contract checked above. */
    if (has_interp) {
        elf_reject("PT_INTERP", eh,
                   "dynamically linked image - NEWOS has no dynamic loader");
        return -1;
    }
    if (has_tls)
        pr_debug("proc: ELF64 has PT_TLS - loader ignores it, the program "
                 "must set its own FS base via SYS_ARCH_PRCTL\n");
    if (nloads == 0) {
        pr_warn("proc: ELF64 has no PT_LOAD segments\n");
        return -1;
    }
    if (!entry_in_exec) {
        pr_warn("proc: ELF64 entry %llx not in any executable PT_LOAD\n",
                (unsigned long long)eh->e_entry);
        return -1;
    }

    /* Reject overlapping PT_LOAD byte ranges: load order must not decide
     * which contents/flags win for a page. (Page-granularity sharing of
     * disjoint ranges already fails in vmm_map_pages; the NEWOS link
     * profile emits page-separated segments.) e_phnum is capped above, so
     * this pairwise audit is trivial; ranges are overflow-free because
     * the loop above forced vaddr+memsz <= USER_SPACE_END. */
    for (unsigned i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *a = (const struct elf64_phdr *)
            (img->data + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (a->p_type != PT_LOAD)
            continue;
        u64 a_end = a->p_vaddr + a->p_memsz;
        for (unsigned j = i + 1; j < eh->e_phnum; j++) {
            const struct elf64_phdr *b = (const struct elf64_phdr *)
                (img->data + eh->e_phoff + (size_t)j * eh->e_phentsize);
            if (b->p_type != PT_LOAD)
                continue;
            u64 b_end = b->p_vaddr + b->p_memsz;
            if (a->p_vaddr < b_end && b->p_vaddr < a_end) {
                pr_warn("proc: ELF64 overlapping PT_LOAD [%llx,%llx) and [%llx,%llx)\n",
                        (unsigned long long)a->p_vaddr,
                        (unsigned long long)a_end,
                        (unsigned long long)b->p_vaddr,
                        (unsigned long long)b_end);
                return -1;
            }
        }
    }

    img->entry = eh->e_entry;
    img->load_start = ~0ull;
    img->load_end = 0;
    img->nsegments = 0;
    return 0;
}

u32 elf_flags_for(u32 p_flags)
{
    u32 flags = VMM_PRESENT | VMM_USER;
    if (p_flags & PF_W)
        flags |= VMM_WRITE;
    if (!(p_flags & PF_X))
        flags |= VMM_NX;
    return flags;
}

static int elf_map_segment(struct elf_image *img,
                           const struct elf64_phdr *ph,
                           struct vmm_address_space *as)
{
    uintptr_t p_vaddr = ph->p_vaddr;
    uintptr_t p_filesz = ph->p_filesz;
    uintptr_t p_memsz = ph->p_memsz;

    if (p_memsz == 0 || p_filesz > p_memsz)
        return -1;
    /* Overflow-safe virtual range: p_vaddr/p_memsz are attacker-controlled
     * (ELF from VFS). Forcing [p_vaddr, p_vaddr+p_memsz) inside the user
     * half before any addition makes ALIGN_UP below wrap-free
     * (vend <= USER_SPACE_END, which is page-aligned) and keeps the
     * p_vaddr+p_filesz bound in the memcpy loop sound the same way. */
    if (p_vaddr < (uintptr_t)USER_SPACE_BASE ||
        p_vaddr >= (uintptr_t)USER_SPACE_END ||
        p_memsz > (uintptr_t)USER_SPACE_END - p_vaddr)
        return -1;
    /* Overflow-safe bounds check: p_offset/p_filesz are attacker-controlled
     * (ELF from VFS). p_offset+p_filesz could wrap to a small value and
     * bypass a naive `> size` test, leading to OOB memcpy. */
    if (ph->p_offset > img->size || p_filesz > img->size - ph->p_offset)
        return -1;
    uintptr_t vstart = ALIGN_DOWN(p_vaddr, PAGE_SIZE);
    uintptr_t vend = ALIGN_UP(p_vaddr + p_memsz, PAGE_SIZE);
    if (vend < p_vaddr)                 /* overflow (now unreachable) */
        return -1;
    if (vstart < (uintptr_t)USER_SPACE_BASE || vend > (uintptr_t)USER_SPACE_END)
        return -1;

    u32 flags = elf_flags_for(ph->p_flags);

    for (uintptr_t va = vstart; va < vend; va += PAGE_SIZE) {
        u64 frame;
        if (phys_alloc_frame(&frame) != 0)
            return -1;

        u8 *page = (u8 *)phys_to_virt(frame << PAGE_SHIFT);
        memset(page, 0, PAGE_SIZE);

        /* Copy file bytes overlapping this page; the rest stays zero
         * (that is the BSS tail of the segment). */
        uintptr_t src_begin = MAX(va, p_vaddr);
        uintptr_t src_end = MIN(va + PAGE_SIZE, p_vaddr + p_filesz);
        if (src_end > src_begin) {
            uintptr_t in_page = src_begin - va;
            uintptr_t in_file = src_begin - p_vaddr;
            memcpy(page + in_page, img->data + ph->p_offset + in_file,
                   src_end - src_begin);
        }

        if (vmm_map_pages(as, va, frame << PAGE_SHIFT, 1, flags) != 0) {
            phys_free_frame(frame);
            return -1;
        }
        img->nsegments++;
    }

    if (vstart < img->load_start)
        img->load_start = vstart;
    if (vend > img->load_end)
        img->load_end = vend;
    return 0;
}

int elf_load_segments(struct elf_image *img, struct vmm_address_space *as)
{
    if (!img || !img->data || !as)
        return -1;
    /* Self-defending: never trust that the caller ran elf_validate() —
     * the phdr walk below dereferences e_phoff/e_phnum directly. */
    if (elf_validate(img) != 0)
        return -1;

    const struct elf64_ehdr *eh = (const struct elf64_ehdr *)img->data;

    for (u16 i = 0; i < eh->e_phnum; i++) {
        const struct elf64_phdr *ph = (const struct elf64_phdr *)
            (img->data + eh->e_phoff + (size_t)i * eh->e_phentsize);
        if (ph->p_type != PT_LOAD)
            continue;
        if (elf_map_segment(img, ph, as) != 0)
            return -1;
    }
    return 0;
}

int elf_entry_valid(struct elf_image *img, struct vmm_address_space *as)
{
    if (!img || !as)
        return -1;
    if (img->entry < (uintptr_t)USER_SPACE_BASE ||
        img->entry >= (uintptr_t)USER_SPACE_END)
        return -1;

    u32 flags = 0;
    if (!vmm_page_lookup(as, img->entry, NULL, &flags))
        return -1;
    if (!(flags & VMM_PRESENT) || !(flags & VMM_USER))
        return -1;
    if (flags & VMM_NX)
        return -1;                     /* entry must be executable */
    return 0;
}