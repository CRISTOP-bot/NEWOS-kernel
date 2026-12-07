/*
 * Maintainer: Cristopher Borjas <borjascristopher88@gmail.com>
 * Source: kernel/core/core_panic.c
 * Description: NEWOS kernel core module
 * Added: 2026-10-17
 */
#include <core/core_panic.h>
#include <core/core_printk.h>
#include <x86_cpu.h>

void __noreturn panic(const char *fmt, ...)
{
    cpu_cli();

    printk("\n");
    printk("\x1B[1;31m");
    printk("###############################################################################\n");
    printk("#                                                                             #\n");
    printk("#   ███╗   ██╗███████╗██╗    ██╗ ██████╗ ███████╗     ██████╗ ██╗███████╗   #\n");
    printk("#   ████╗  ██║██╔════╝██║    ██║██╔═══██╗██╔════╝     ██╔══██╗██║██╔════╝   #\n");
    printk("#   ██╔██╗ ██║█████╗  ██║ █╗ ██║██║   ██║███████╗     ██║  ██║██║█████╗     #\n");
    printk("#   ██║╚██╗██║██╔══╝  ██║███╗██║██║   ██║╚════██║     ██║  ██║██║██╔══╝     #\n");
    printk("#   ██║ ╚████║███████╗╚███╔███╔╝╚██████╔╝███████║     ██████╔╝██║███████╗   #\n");
    printk("#   ╚═╝  ╚═══╝╚══════╝ ╚══╝╚══╝  ╚═════╝ ╚══════╝     ╚═════╝ ╚═╝╚══════╝   #\n");
    printk("#                                                                             #\n");
    printk("#                      K E R N E L   P A N I C                               #\n");
    printk("#                                                                             #\n");
    printk("###############################################################################\n");
    printk("\x1B[0m\n");
    printk("\x1B[1;37m  NEWOS has encountered a fatal condition. Execution cannot continue.\x1B[0m\n");
    printk("\x1B[1;31m  The kernel refuses to guess. The kernel refuses to continue.\x1B[0m\n");
    printk("\n");
    printk("  [ FATAL ] ");
    {
        __builtin_va_list args;
        __builtin_va_start(args, fmt);
        vprintk(fmt, args);
        __builtin_va_end(args);
    }
    printk("\n\n");
    printk("  ---------------------------------------------------------------------------\n");
    printk("  State    : HALTED\n");
    printk("  Action   : Power off or reset the machine.\n");
    printk("  Policy   : No unsafe recovery. No silent corruption. No excuses.\n");
    printk("  ---------------------------------------------------------------------------\n");
    printk("\n");
    printk("\x1B[1;31m  SYSTEM LOCKED. HUMAN INTERVENTION REQUIRED.\x1B[0m\n");

    for (;;)
        cpu_hlt();
}

void __noreturn halt(void)
{
    cpu_cli();
    for (;;)
        cpu_hlt();
}