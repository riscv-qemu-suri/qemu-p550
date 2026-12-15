#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "exec/cpu-defs.h"
#include "system/dma.h"
#include "target/riscv/cpu.h"
#include <libfdt.h>

#define EIC7700_VIRTIO_MMIO_BASE 0x10008000ULL
#define EIC7700_VIRTIO_MMIO_SIZE 0x1000ULL
#define EIC7700_VIRTIO_MMIO_IRQ  8
#define EIC7700_PLIC_PHANDLE     0x0b

static bool eic7700_dtb_patched;

void eic7700_try_patch_guest_dtb(CPURISCVState *env);

static bool try_patch_at_addr(uint64_t dtb_addr)
{
    uint32_t magic = 0, totalsize = 0, new_size;
    void *fdt;
    int soc_off, chosen_off, node_off, len;
    const char *compat;
    bool has_bootargs = false;

    if (dma_memory_read(&address_space_memory, dtb_addr, &magic, 4,
                        MEMTXATTRS_UNSPECIFIED) != MEMTX_OK ||
        be32_to_cpu(magic) != FDT_MAGIC) {
        return false;
    }
    if (dma_memory_read(&address_space_memory, dtb_addr + 4, &totalsize, 4,
                        MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        return false;
    }
    totalsize = be32_to_cpu(totalsize);
    if (totalsize < 0x1000 || totalsize > (2 * 1024 * 1024)) {
        return false;
    }

    new_size = totalsize + 512;
    fdt = g_malloc0(new_size);
    if (dma_memory_read(&address_space_memory, dtb_addr, fdt, totalsize,
                        MEMTXATTRS_UNSPECIFIED) != MEMTX_OK ||
        fdt_check_header(fdt) != 0) {
        g_free(fdt);
        return false;
    }

    compat = fdt_getprop(fdt, 0, "compatible", &len);
    if (!compat || !memmem(compat, len, "eswin,eic7700", 13)) {
        g_free(fdt);
        return false;
    }

    soc_off = fdt_path_offset(fdt, "/soc");
    if (soc_off < 0 ||
        fdt_subnode_offset(fdt, soc_off, "virtio_mmio@10008000") >= 0 ||
        fdt_open_into(fdt, fdt, new_size) != 0) {
        g_free(fdt);
        return false;
    }

    soc_off = fdt_path_offset(fdt, "/soc");
    if (soc_off >= 0) {
        uint32_t plic_phandle = EIC7700_PLIC_PHANDLE;
        int plic_off = fdt_path_offset(fdt, "/soc/interrupt-controller@c000000");
        if (plic_off >= 0) {
            uint32_t ph = fdt_get_phandle(fdt, plic_off);
            if (ph != 0 && ph != (uint32_t)-1) {
                plic_phandle = ph;
            }
        }

        node_off = fdt_add_subnode(fdt, soc_off, "virtio_mmio@10008000");
        if (node_off >= 0) {
            uint32_t reg_cells[4] = {
                cpu_to_be32((uint32_t)(EIC7700_VIRTIO_MMIO_BASE >> 32)),
                cpu_to_be32((uint32_t)EIC7700_VIRTIO_MMIO_BASE),
                cpu_to_be32((uint32_t)(EIC7700_VIRTIO_MMIO_SIZE >> 32)),
                cpu_to_be32((uint32_t)EIC7700_VIRTIO_MMIO_SIZE),
            };
            uint32_t irq_cell = cpu_to_be32(EIC7700_VIRTIO_MMIO_IRQ);
            uint32_t iparent_cell = cpu_to_be32(plic_phandle);

            fdt_setprop_string(fdt, node_off, "compatible", "virtio,mmio");
            fdt_setprop(fdt, node_off, "reg", reg_cells, sizeof(reg_cells));
            fdt_setprop(fdt, node_off, "interrupt-parent", &iparent_cell, sizeof(iparent_cell));
            fdt_setprop(fdt, node_off, "interrupts", &irq_cell, sizeof(irq_cell));
            info_report("eic7700-dtb: injected virtio_mmio@10008000 (IRQ %d) at DTB 0x%" PRIx64,
                        EIC7700_VIRTIO_MMIO_IRQ, dtb_addr);
        }

        int node2_off = fdt_add_subnode(fdt, soc_off, "virtio_mmio@10007000");
        if (node2_off >= 0) {
            uint32_t reg2[4] = { 0, cpu_to_be32(0x10007000), 0, cpu_to_be32(0x1000) };
            uint32_t irq2 = cpu_to_be32(7);
            uint32_t ip2 = cpu_to_be32(plic_phandle);

            fdt_setprop_string(fdt, node2_off, "compatible", "virtio,mmio");
            fdt_setprop(fdt, node2_off, "reg", reg2, sizeof(reg2));
            fdt_setprop(fdt, node2_off, "interrupt-parent", &ip2, sizeof(ip2));
            fdt_setprop(fdt, node2_off, "interrupts", &irq2, sizeof(irq2));
            info_report("eic7700-dtb: injected virtio_mmio@10007000 (IRQ 7) at DTB 0x%" PRIx64,
                        dtb_addr);
        }
    }

    int mmc_off = fdt_path_offset(fdt, "/soc/mmc@50450000");
    if (mmc_off >= 0) {
        fdt_delprop(fdt, mmc_off, "dma-ranges");
        fdt_setprop(fdt, mmc_off, "dma-coherent", NULL, 0);
    }

    /* Remove dma-ranges from all nodes so 64-bit ADMA2 uses 1:1 CPU physical addresses */
    for (int off = fdt_next_node(fdt, -1, NULL); off >= 0; off = fdt_next_node(fdt, off, NULL)) {
        if (fdt_delprop(fdt, off, "dma-ranges") == 0) {
            const char *nname = fdt_get_name(fdt, off, NULL);
            info_report("eic7700-dtb: removed dma-ranges from %s", nname ? nname : "node");
        }
        const char *nname = fdt_get_name(fdt, off, NULL);
        if (nname && strstr(nname, "50450000")) {
            fdt_delprop(fdt, off, "iommus");
            fdt_setprop_string(fdt, off, "compatible", "eswin,emmc-sdhci-5.1");
            fdt_setprop(fdt, off, "dma-coherent", NULL, 0);
            info_report("eic7700-dtb: patched eMMC node %s (PIO/non-CQE)", nname);
        }
        if (nname && strstr(nname, "50900000")) {
            uint32_t uart_irq = cpu_to_be32(96);
            fdt_setprop_inplace(fdt, off, "interrupts", &uart_irq, sizeof(uart_irq));
            info_report("eic7700-dtb: patched UART0 node %s -> irq=96 (inplace)", nname);
        }
        if (nname && (strstr(nname, "502a0000") || strstr(nname, "502c0000"))) {
            fdt_setprop_string(fdt, off, "status", "disabled");
            info_report("eic7700-dtb: disabled %s to prevent shutdown NULL deref", nname);
        }
    }

    chosen_off = fdt_path_offset(fdt, "/chosen");
    if (chosen_off >= 0) {
        const char *bootargs = fdt_getprop(fdt, chosen_off, "bootargs", &len);
        if (bootargs) {
            has_bootargs = true;
            if (!strstr(bootargs, "console=ttyS0")) {
                char *new_args = g_strdup_printf("%s rw console=ttyS0,115200 systemd.mask=boot-efi.mount systemd.mask=systemd-timesyncd.service systemd.mask=snapd.service systemd.mask=snapd.seeded.service systemd.mask=snapd.apparmor.service systemd.unit=multi-user.target", bootargs);
                fdt_setprop_string(fdt, chosen_off, "bootargs", new_args);
                g_free(new_args);
                info_report("eic7700-dtb: appended console=ttyS0,115200 systemd.show_status=1 systemd.log_target=console systemd.journald.forward_to_console=1 systemd.log_color=0 systemd.log_level=info systemd.default_timeout_start_sec=15s");
            }
        }
    }

    fdt_pack(fdt);
    dma_memory_write(&address_space_memory, dtb_addr, fdt, fdt_totalsize(fdt), MEMTXATTRS_UNSPECIFIED);
    g_free(fdt);
    return has_bootargs;
}

void eic7700_try_patch_guest_dtb(CPURISCVState *env)
{
    if (eic7700_dtb_patched || env->priv != PRV_S) {
        return;
    }
    for (uint64_t addr = 0x80000000ULL; addr < 0x880000000ULL; addr += 0x1000ULL) {
        if (try_patch_at_addr(addr)) {
            eic7700_dtb_patched = true;
            break;
        }
    }
}
