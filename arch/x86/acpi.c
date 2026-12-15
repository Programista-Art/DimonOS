#include "acpi.h"
#include "mm.h"
#include <stdint.h>
#include <stddef.h>

void *memset(void *s, int c, size_t n);
void  serial_printf(const char *fmt, ...);

static int acpi_memeq(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (size_t i = 0; i < n; i++) {
        if (pa[i] != pb[i]) return 0;
    }
    return 1;
}

static AcpiInfo g_acpi_info;

static inline uint16_t acpi_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t acpi_rd32(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static inline uint64_t acpi_rd64(const uint8_t *p) {
    return (uint64_t)acpi_rd32(p) | ((uint64_t)acpi_rd32(p + 4) << 32);
}

static int acpi_checksum_ok(const uint8_t *buf, size_t len) {
    uint8_t sum = 0;
    for (size_t i = 0; i < len; i++) {
        sum = (uint8_t)(sum + buf[i]);
    }
    return (sum == 0u) ? 1 : 0;
}

static int acpi_flags_valid(uint16_t flags) {
    uint16_t pol  = flags & 0x3u;
    uint16_t trig = (flags >> 2) & 0x3u;
    /* Polarity 2 and trigger mode 2 are reserved by ACPI specification. */
    if (pol == 2u || trig == 2u) return 0;
    return 1;
}

int acpi_validate_rsdp(const uint8_t *buf, size_t avail_len, AcpiRsdpInfo *out) {
    if (!buf || !out || avail_len < 20u) return ACPI_ERR_TRUNCATED;
    memset(out, 0, sizeof(*out));

    if (!acpi_memeq(buf, "RSD PTR ", 8u)) return ACPI_ERR_SIG;
    if (!acpi_checksum_ok(buf, 20u)) return ACPI_ERR_CHECKSUM;

    uint8_t rev = buf[15];
    uint32_t rsdt32 = acpi_rd32(buf + 16);

    if (rev == 0u) {
        if (rsdt32 == 0u) return ACPI_ERR_INVALID;
        out->revision  = 0u;
        out->length    = 20u;
        out->rsdt_phys = (uint64_t)rsdt32;
        out->xsdt_phys = 0ULL;
        out->use_xsdt  = 0;
        return ACPI_OK;
    }

    if (rev == 1u) {
        /* ACPI revision 1 is undefined/invalid. */
        return ACPI_ERR_INVALID;
    }

    /* ACPI 2.0+ (revision >= 2). */
    if (avail_len < 36u) return ACPI_ERR_TRUNCATED;
    uint32_t len = acpi_rd32(buf + 20);
    if (len < 36u || len > 4096u || (size_t)len > avail_len) {
        return ACPI_ERR_LENGTH;
    }
    if (!acpi_checksum_ok(buf, (size_t)len)) {
        return ACPI_ERR_CHECKSUM;
    }

    uint64_t xsdt64 = acpi_rd64(buf + 24);
    if (xsdt64 > PTE_ADDR_MASK) return ACPI_ERR_INVALID;
    if (xsdt64 == 0ULL && rsdt32 == 0u) return ACPI_ERR_INVALID;

    out->revision  = rev;
    out->length    = len;
    out->rsdt_phys = (uint64_t)rsdt32;
    out->xsdt_phys = xsdt64;
    out->use_xsdt  = (xsdt64 != 0ULL) ? 1 : 0;
    return ACPI_OK;
}

int acpi_parse_root_sdt(const uint8_t *buf, size_t buf_len, int is_xsdt,
                        uint64_t *out_addrs, uint32_t max_addrs, uint32_t *out_count) {
    if (!buf || !out_addrs || !out_count || buf_len < 36u) return ACPI_ERR_TRUNCATED;
    *out_count = 0;

    const char *want_sig = is_xsdt ? "XSDT" : "RSDT";
    if (!acpi_memeq(buf, want_sig, 4u)) return ACPI_ERR_SIG;

    uint32_t tbl_len = acpi_rd32(buf + 4);
    if (tbl_len < 36u || tbl_len > ACPI_MAX_TABLE_SIZE || (size_t)tbl_len > buf_len) {
        return ACPI_ERR_LENGTH;
    }
    if (!acpi_checksum_ok(buf, (size_t)tbl_len)) {
        return ACPI_ERR_CHECKSUM;
    }

    uint32_t entry_sz = is_xsdt ? 8u : 4u;
    uint32_t payload  = tbl_len - 36u;
    if ((payload % entry_sz) != 0u) {
        return ACPI_ERR_TRUNCATED;
    }
    uint32_t count = payload / entry_sz;
    if (count > ACPI_MAX_ROOT_ENTRIES || count > max_addrs) {
        return ACPI_ERR_LENGTH;
    }

    uint32_t unique_count = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t addr = is_xsdt ? acpi_rd64(buf + 36u + i * 8u)
                                : (uint64_t)acpi_rd32(buf + 36u + i * 4u);
        if (addr == 0ULL || addr > PTE_ADDR_MASK) {
            return ACPI_ERR_INVALID;
        }
        /* S0.7: Real firmware occasionally emits duplicate entries in XSDT/RSDT.
         * Skip duplicate pointers with a warning instead of failing ACPI init. */
        int dup = 0;
        for (uint32_t j = 0; j < unique_count; j++) {
            if (out_addrs[j] == addr) {
                dup = 1;
                break;
            }
        }
        if (dup) {
            serial_printf("[ACPI] Warning: skipping duplicate root %s entry[%u] -> 0x%llX.\n",
                          want_sig, i, (unsigned long long)addr);
            continue;
        }
        out_addrs[unique_count++] = addr;
    }

    *out_count = unique_count;
    return ACPI_OK;
}

int acpi_parse_madt(const uint8_t *buf, size_t buf_len, AcpiInfo *out) {
    if (!buf || !out || buf_len < 44u) return ACPI_ERR_TRUNCATED;
    if (!acpi_memeq(buf, "APIC", 4u)) return ACPI_ERR_SIG;

    uint32_t tbl_len = acpi_rd32(buf + 4);
    if (tbl_len < 44u || tbl_len > ACPI_MAX_TABLE_SIZE || (size_t)tbl_len > buf_len) {
        return ACPI_ERR_LENGTH;
    }
    if (!acpi_checksum_ok(buf, (size_t)tbl_len)) {
        return ACPI_ERR_CHECKSUM;
    }

    uint64_t lapic_phys = (uint64_t)acpi_rd32(buf + 36);
    uint32_t madt_flags = acpi_rd32(buf + 40);

    out->has_madt     = 0;
    out->lapic_phys   = lapic_phys;
    out->madt_flags   = madt_flags;
    out->cpu_count    = 0;
    out->cpu_ignored  = 0;
    out->ioapic_count = 0;
    out->iso_count    = 0;
    out->nmi_count    = 0;

    uint32_t off = 44u;
    while (off < tbl_len) {
        if (tbl_len - off < 2u) return ACPI_ERR_TRUNCATED;
        uint8_t rec_type = buf[off];
        uint8_t rec_len  = buf[off + 1u];
        if (rec_len < 2u || (uint32_t)rec_len > tbl_len - off) {
            return ACPI_ERR_TRUNCATED;
        }

        const uint8_t *rec = buf + off;
        switch (rec_type) {
        case 0u: { /* Processor Local APIC */
            if (rec_len != 8u) return ACPI_ERR_LENGTH;
            if (out->cpu_count < ACPI_MAX_CPUS) {
                AcpiCpuEntry *c = &out->cpus[out->cpu_count++];
                c->acpi_uid  = (uint32_t)rec[2];
                c->apic_id   = (uint32_t)rec[3];
                c->flags     = acpi_rd32(rec + 4);
                c->is_x2apic = 0u;
            } else {
                out->cpu_ignored++;
            }
            break;
        }
        case 1u: { /* I/O APIC */
            if (rec_len != 12u) return ACPI_ERR_LENGTH;
            uint8_t  id   = rec[2];
            uint32_t addr = acpi_rd32(rec + 4);
            uint32_t gsi  = acpi_rd32(rec + 8);
            if (addr == 0u || (addr & 0xFFFu) != 0u ||
                vmm_phys_intersects_ram((uint64_t)addr, PAGE_SIZE)) {
                return ACPI_ERR_INVALID;
            }
            for (uint32_t i = 0; i < out->ioapic_count; i++) {
                if (out->ioapics[i].mmio_addr == addr || out->ioapics[i].gsi_base == gsi) {
                    return ACPI_ERR_OVERLAP;
                }
            }
            /* S0.4: Never silently drop IOAPICs beyond ACPI_MAX_IOAPICS. */
            if (out->ioapic_count >= ACPI_MAX_IOAPICS) {
                serial_printf("[ACPI] MADT exceeds ACPI_MAX_IOAPICS (%u); rejecting MADT.\n",
                              (unsigned)ACPI_MAX_IOAPICS);
                return ACPI_ERR_OVERFLOW;
            }
            AcpiIoapicEntry *io = &out->ioapics[out->ioapic_count++];
            io->ioapic_id = id;
            io->mmio_addr = addr;
            io->gsi_base  = gsi;
            break;
        }
        case 2u: { /* Interrupt Source Override (ISO) */
            if (rec_len != 10u) return ACPI_ERR_LENGTH;
            uint8_t  bus   = rec[2];
            uint8_t  src   = rec[3];
            uint32_t gsi   = acpi_rd32(rec + 4);
            uint16_t flags = acpi_rd16(rec + 8);
            if (bus != 0u || src >= 16u || !acpi_flags_valid(flags)) {
                return ACPI_ERR_INVALID;
            }
            int exact_dup = 0;
            for (uint32_t i = 0; i < out->iso_count; i++) {
                if (out->isos[i].source == src) {
                    if (out->isos[i].gsi != gsi || out->isos[i].flags != flags) {
                        return ACPI_ERR_OVERLAP;
                    }
                    exact_dup = 1;
                }
            }
            if (exact_dup) break;
            /* S0.4: Never silently drop ISOs beyond ACPI_MAX_ISOS. */
            if (out->iso_count >= ACPI_MAX_ISOS) {
                serial_printf("[ACPI] MADT exceeds ACPI_MAX_ISOS (%u); rejecting MADT.\n",
                              (unsigned)ACPI_MAX_ISOS);
                return ACPI_ERR_OVERFLOW;
            }
            AcpiIsoEntry *iso = &out->isos[out->iso_count++];
            iso->bus    = bus;
            iso->source = src;
            iso->gsi    = gsi;
            iso->flags  = flags;
            break;
        }
        case 3u: { /* IOAPIC NMI Source */
            if (rec_len != 8u) return ACPI_ERR_LENGTH;
            uint16_t flags = acpi_rd16(rec + 2);
            if (!acpi_flags_valid(flags)) return ACPI_ERR_INVALID;
            break;
        }
        case 4u: { /* Local APIC NMI */
            if (rec_len != 6u) return ACPI_ERR_LENGTH;
            uint8_t  uid   = rec[2];
            uint16_t flags = acpi_rd16(rec + 3);
            uint8_t  lint  = rec[5];
            if (lint > 1u || !acpi_flags_valid(flags)) return ACPI_ERR_INVALID;
            if (out->nmi_count < ACPI_MAX_NMIS) {
                AcpiLapicNmiEntry *n = &out->nmis[out->nmi_count++];
                n->acpi_uid  = (uint32_t)uid;
                n->flags     = flags;
                n->lint      = lint;
                n->is_x2apic = 0u;
            }
            break;
        }
        case 5u: { /* Local APIC Address Override */
            if (rec_len != 12u) return ACPI_ERR_LENGTH;
            uint64_t ov = acpi_rd64(rec + 4);
            if (ov == 0ULL || (ov & (PAGE_SIZE - 1ULL)) != 0ULL || ov > PTE_ADDR_MASK ||
                vmm_phys_intersects_ram(ov, PAGE_SIZE)) {
                return ACPI_ERR_INVALID;
            }
            out->lapic_phys = ov;
            break;
        }
        case 9u: { /* Processor Local x2APIC */
            if (rec_len != 16u) return ACPI_ERR_LENGTH;
            if (out->cpu_count < ACPI_MAX_CPUS) {
                AcpiCpuEntry *c = &out->cpus[out->cpu_count++];
                c->apic_id   = acpi_rd32(rec + 4);
                c->flags     = acpi_rd32(rec + 8);
                c->acpi_uid  = acpi_rd32(rec + 12);
                c->is_x2apic = 1u;
            } else {
                out->cpu_ignored++;
            }
            break;
        }
        case 10u: { /* Local x2APIC NMI */
            if (rec_len != 12u) return ACPI_ERR_LENGTH;
            uint16_t flags = acpi_rd16(rec + 2);
            uint32_t uid   = acpi_rd32(rec + 4);
            uint8_t  lint  = rec[8];
            if (lint > 1u || !acpi_flags_valid(flags)) return ACPI_ERR_INVALID;
            if (out->nmi_count < ACPI_MAX_NMIS) {
                AcpiLapicNmiEntry *n = &out->nmis[out->nmi_count++];
                n->acpi_uid  = uid;
                n->flags     = flags;
                n->lint      = lint;
                n->is_x2apic = 1u;
            }
            break;
        }
        default:
            /* Unknown future MADT entry type: already bounds-checked via rec_len. */
            break;
        }

        off += (uint32_t)rec_len;
    }

    if (out->lapic_phys == 0ULL || (out->lapic_phys & (PAGE_SIZE - 1ULL)) != 0ULL ||
        vmm_phys_intersects_ram(out->lapic_phys, PAGE_SIZE)) {
        return ACPI_ERR_INVALID;
    }
    if (out->ioapic_count == 0u) {
        return ACPI_ERR_NOT_FOUND;
    }

    out->has_madt = 1;
    return ACPI_OK;
}

int acpi_parse_hpet(const uint8_t *buf, size_t buf_len, AcpiInfo *out) {
    if (!buf || !out || buf_len < 56u) return ACPI_ERR_TRUNCATED;
    if (!acpi_memeq(buf, "HPET", 4u)) return ACPI_ERR_SIG;

    uint32_t tbl_len = acpi_rd32(buf + 4);
    if (tbl_len < 56u || tbl_len > ACPI_MAX_TABLE_SIZE || (size_t)tbl_len > buf_len) {
        return ACPI_ERR_LENGTH;
    }
    if (!acpi_checksum_ok(buf, (size_t)tbl_len)) {
        return ACPI_ERR_CHECKSUM;
    }

    /* Generic Address Structure at offset 40: space_id=0 (System Memory MMIO). */
    uint8_t  space_id  = buf[40];
    uint64_t base_addr = acpi_rd64(buf + 44);
    if (space_id != 0u || base_addr == 0ULL || base_addr > PTE_ADDR_MASK ||
        (base_addr & (PAGE_SIZE - 1ULL)) != 0ULL ||
        vmm_phys_intersects_ram(base_addr, PAGE_SIZE)) {
        return ACPI_ERR_INVALID;
    }

    out->has_hpet      = 1;
    out->hpet_phys     = base_addr;
    out->hpet_number   = buf[52];
    out->hpet_min_tick = acpi_rd16(buf + 53);
    return ACPI_OK;
}

/* S0.2 / S0.3: Map a bounded physical ACPI window:
 * - Use HHDM ONLY when the entire [phys, phys + len) lies inside one HHDM RAM span.
 * - Use temporary UC MMIO ONLY when the entire page-aligned range is outside all HHDM/RAM spans.
 * - Reject any range that straddles a RAM/Reserved boundary (no mixed WB/UC aliasing). */
static const uint8_t *acpi_map_window(uint64_t phys, size_t len, int *out_was_mmio) {
    if (out_was_mmio) *out_was_mmio = 0;
    if (phys == 0ULL || len == 0u || len > ACPI_MAX_TABLE_SIZE) return NULL;
    if (phys > PTE_ADDR_MASK || (uint64_t)len > UINT64_MAX - phys) return NULL;
    if (phys + (uint64_t)len - 1ULL > PTE_ADDR_MASK) return NULL;

    if (vmm_hhdm_range_mapped(phys, len)) {
        return (const uint8_t *)vmm_phys_to_hhdm(phys);
    }
    if (vmm_phys_intersects_ram(phys, (uint64_t)len)) {
        serial_printf("[ACPI] Rejecting straddling/RAM-aliasing table window [0x%llX..0x%llX).\n",
                      (unsigned long long)phys, (unsigned long long)(phys + (uint64_t)len));
        return NULL;
    }
    const uint8_t *p = (const uint8_t *)vmm_map_mmio(phys, len, VMM_CACHE_UC);
    if (p && out_was_mmio) *out_was_mmio = 1;
    return p;
}

static void acpi_unmap_window(const uint8_t *ptr, size_t len, int was_mmio) {
    if (was_mmio && ptr && len > 0u) {
        (void)vmm_unmap_mmio((void *)(uintptr_t)ptr, len);
    }
}

#ifdef DIMON_SELFTEST
int acpi_test_map_window(uint64_t phys, size_t len) {
    int was_mmio = 0;
    const uint8_t *p = acpi_map_window(phys, len, &was_mmio);
    if (!p) return -1;
    acpi_unmap_window(p, len, was_mmio);
    return 0;
}
#endif

/* Safely map and checksum an ACPI SDT at physical address `phys` without trusting
 * its header length before bounding it to [36 .. ACPI_MAX_TABLE_SIZE].
 * Caller must release via acpi_unmap_window(*out_ptr, *out_len, *out_was_mmio). */
static int acpi_map_sdt(uint64_t phys, const uint8_t **out_ptr,
                        uint32_t *out_len, int *out_was_mmio) {
    if (!out_ptr || !out_len || !out_was_mmio) return ACPI_ERR_INVALID;
    *out_ptr      = NULL;
    *out_len      = 0;
    *out_was_mmio = 0;

    int hdr_mmio = 0;
    const uint8_t *hdr = acpi_map_window(phys, 36u, &hdr_mmio);
    if (!hdr) return ACPI_ERR_UNMAPPED;

    uint32_t tbl_len = acpi_rd32(hdr + 4);
    acpi_unmap_window(hdr, 36u, hdr_mmio);

    if (tbl_len < 36u || tbl_len > ACPI_MAX_TABLE_SIZE) {
        return ACPI_ERR_LENGTH;
    }
    if ((uint64_t)tbl_len > UINT64_MAX - phys) {
        return ACPI_ERR_LENGTH;
    }

    int full_mmio = 0;
    const uint8_t *full = acpi_map_window(phys, (size_t)tbl_len, &full_mmio);
    if (!full) return ACPI_ERR_UNMAPPED;

    if (!acpi_checksum_ok(full, (size_t)tbl_len)) {
        acpi_unmap_window(full, (size_t)tbl_len, full_mmio);
        return ACPI_ERR_CHECKSUM;
    }

    *out_ptr      = full;
    *out_len      = tbl_len;
    *out_was_mmio = full_mmio;
    return ACPI_OK;
}

typedef struct {
    uint64_t start;
    uint64_t end;
} AcpiRange;

int acpi_init(const uint8_t *rsdp2, size_t rsdp2_len,
              const uint8_t *rsdp1, size_t rsdp1_len) {
    memset(&g_acpi_info, 0, sizeof(g_acpi_info));

    AcpiRsdpInfo rsdp;
    int rc = ACPI_ERR_NOT_FOUND;
    int from_tag15 = 0;

    if (rsdp2 && rsdp2_len >= 20u) {
        rc = acpi_validate_rsdp(rsdp2, rsdp2_len, &rsdp);
        if (rc == ACPI_OK) {
            from_tag15 = 1;
        } else {
            serial_printf("[ACPI] Multiboot2 Tag 15 (ACPI 2.0+) RSDP rejected (rc=%d); trying Tag 14.\n", rc);
        }
    }
    if (rc != ACPI_OK && rsdp1 && rsdp1_len >= 20u) {
        rc = acpi_validate_rsdp(rsdp1, rsdp1_len, &rsdp);
        if (rc != ACPI_OK) {
            serial_printf("[ACPI] Multiboot2 Tag 14 (ACPI 1.0) RSDP rejected (rc=%d).\n", rc);
        }
    }
    if (rc != ACPI_OK) {
        serial_printf("[ACPI] No valid RSDP found in Multiboot2 tags; legacy PIC fallback will be used.\n");
        return rc;
    }

    g_acpi_info.rsdp_rev = rsdp.revision;
    uint64_t root_phys = rsdp.use_xsdt ? rsdp.xsdt_phys : rsdp.rsdt_phys;
    int      use_xsdt  = rsdp.use_xsdt;

    const uint8_t *root_ptr  = NULL;
    uint32_t       root_len  = 0;
    int            root_mmio = 0;
    rc = acpi_map_sdt(root_phys, &root_ptr, &root_len, &root_mmio);
    if (rc != ACPI_OK && use_xsdt && rsdp.rsdt_phys != 0ULL) {
        serial_printf("[ACPI] XSDT at 0x%llX invalid (rc=%d); falling back to RSDT at 0x%llX.\n",
                      (unsigned long long)root_phys, rc, (unsigned long long)rsdp.rsdt_phys);
        use_xsdt  = 0;
        root_phys = rsdp.rsdt_phys;
        rc = acpi_map_sdt(root_phys, &root_ptr, &root_len, &root_mmio);
    }
    if (rc != ACPI_OK) {
        serial_printf("[ACPI] Failed to map/validate %s at 0x%llX (rc=%d).\n",
                      use_xsdt ? "XSDT" : "RSDT", (unsigned long long)root_phys, rc);
        return rc;
    }

    static uint64_t  child_addrs[ACPI_MAX_ROOT_ENTRIES];
    static AcpiRange child_ranges[ACPI_MAX_ROOT_ENTRIES];
    uint32_t child_count = 0;

    rc = acpi_parse_root_sdt(root_ptr, (size_t)root_len, use_xsdt,
                             child_addrs, ACPI_MAX_ROOT_ENTRIES, &child_count);
    acpi_unmap_window(root_ptr, (size_t)root_len, root_mmio);
    if (rc != ACPI_OK) {
        serial_printf("[ACPI] Root %s parse failed (rc=%d).\n",
                      use_xsdt ? "XSDT" : "RSDT", rc);
        return rc;
    }
    g_acpi_info.used_xsdt = use_xsdt;

    uint32_t range_count = 0;
    int madt_found = 0;
    int madt_last_err = ACPI_ERR_NOT_FOUND;

    for (uint32_t i = 0; i < child_count; i++) {
        const uint8_t *tbl      = NULL;
        uint32_t       tlen     = 0;
        int            tbl_mmio = 0;
        int trc = acpi_map_sdt(child_addrs[i], &tbl, &tlen, &tbl_mmio);
        if (trc != ACPI_OK) {
            serial_printf("[ACPI] Warning: skipping invalid SDT[%u] at 0x%llX (rc=%d).\n",
                          i, (unsigned long long)child_addrs[i], trc);
            continue;
        }
        uint64_t ts = child_addrs[i];
        uint64_t te = ts + (uint64_t)tlen;
        /* S0.7: Skip overlapping child tables with a warning instead of aborting ACPI init. */
        int overlaps = 0;
        for (uint32_t j = 0; j < range_count; j++) {
            if (ts < child_ranges[j].end && te > child_ranges[j].start) {
                overlaps = 1;
                break;
            }
        }
        if (overlaps) {
            serial_printf("[ACPI] Warning: skipping overlapping SDT[%u] at [0x%llX..0x%llX).\n",
                          i, (unsigned long long)ts, (unsigned long long)te);
            acpi_unmap_window(tbl, (size_t)tlen, tbl_mmio);
            continue;
        }
        child_ranges[range_count].start = ts;
        child_ranges[range_count].end   = te;
        range_count++;

        if (acpi_memeq(tbl, "APIC", 4u)) {
            if (!madt_found) {
                int mrc = acpi_parse_madt(tbl, (size_t)tlen, &g_acpi_info);
                if (mrc == ACPI_OK) {
                    madt_found = 1;
                } else {
                    madt_last_err = mrc;
                    serial_printf("[ACPI] Warning: MADT at 0x%llX invalid (rc=%d).\n",
                                  (unsigned long long)ts, mrc);
                    g_acpi_info.has_madt     = 0;
                    g_acpi_info.cpu_count    = 0;
                    g_acpi_info.ioapic_count = 0;
                    g_acpi_info.iso_count    = 0;
                    g_acpi_info.nmi_count    = 0;
                }
            } else {
                serial_printf("[ACPI] Warning: ignoring duplicate MADT at 0x%llX; keeping first valid MADT.\n",
                              (unsigned long long)ts);
            }
        } else if (acpi_memeq(tbl, "HPET", 4u) && !g_acpi_info.has_hpet) {
            int hrc = acpi_parse_hpet(tbl, (size_t)tlen, &g_acpi_info);
            if (hrc != ACPI_OK) {
                serial_printf("[ACPI] Optional HPET table rejected (rc=%d); will calibrate LAPIC timer via PIT.\n", hrc);
            }
        }
        /* S0.3: Release temporary UC MMIO mapping immediately after parsing. */
        acpi_unmap_window(tbl, (size_t)tlen, tbl_mmio);
    }

    if (!madt_found) {
        serial_printf("[ACPI] %s parsed (%u tables) but no valid MADT (APIC) found (rc=%d); using PIC fallback.\n",
                      use_xsdt ? "XSDT" : "RSDT", child_count, madt_last_err);
        memset(&g_acpi_info, 0, sizeof(g_acpi_info));
        return madt_last_err;
    }

    g_acpi_info.valid = 1;
    serial_printf("[ACPI] RSDP rev=%u (MB2 Tag %u) -> %s@0x%llX (%u entries): MADT OK\n",
                  (unsigned)g_acpi_info.rsdp_rev,
                  from_tag15 ? 15u : 14u,
                  use_xsdt ? "XSDT" : "RSDT",
                  (unsigned long long)root_phys,
                  (unsigned)child_count);
    serial_printf("[ACPI] MADT: LAPIC=0x%llX flags=0x%X cpus=%u ioapics=%u isos=%u nmis=%u\n",
                  (unsigned long long)g_acpi_info.lapic_phys,
                  (unsigned)g_acpi_info.madt_flags,
                  (unsigned)g_acpi_info.cpu_count,
                  (unsigned)g_acpi_info.ioapic_count,
                  (unsigned)g_acpi_info.iso_count,
                  (unsigned)g_acpi_info.nmi_count);
    if (g_acpi_info.cpu_ignored > 0u) {
        serial_printf("[ACPI] Warning: MADT listed %u CPUs beyond ACPI_MAX_CPUS (%u); capped.\n",
                      (unsigned)g_acpi_info.cpu_ignored, (unsigned)ACPI_MAX_CPUS);
    }
    for (uint32_t i = 0; i < g_acpi_info.ioapic_count; i++) {
        serial_printf("[ACPI]   IOAPIC[%u]: id=%u mmio=0x%08X gsi_base=%u\n",
                      i, (unsigned)g_acpi_info.ioapics[i].ioapic_id,
                      (unsigned)g_acpi_info.ioapics[i].mmio_addr,
                      (unsigned)g_acpi_info.ioapics[i].gsi_base);
    }
    for (uint32_t i = 0; i < g_acpi_info.iso_count; i++) {
        serial_printf("[ACPI]   ISO[%u]: bus=%u irq=%u -> gsi=%u flags=0x%X\n",
                      i, (unsigned)g_acpi_info.isos[i].bus,
                      (unsigned)g_acpi_info.isos[i].source,
                      (unsigned)g_acpi_info.isos[i].gsi,
                      (unsigned)g_acpi_info.isos[i].flags);
    }
    if (g_acpi_info.has_hpet) {
        serial_printf("[ACPI] HPET[%u]: mmio=0x%llX min_tick=%u\n",
                      (unsigned)g_acpi_info.hpet_number,
                      (unsigned long long)g_acpi_info.hpet_phys,
                      (unsigned)g_acpi_info.hpet_min_tick);
    }

    return ACPI_OK;
}

const AcpiInfo *acpi_get_info(void) {
    return &g_acpi_info;
}
