#ifndef DIMON_ARCH_X86_ACPI_H
#define DIMON_ARCH_X86_ACPI_H

#include <stdint.h>
#include <stddef.h>

#define ACPI_MAX_CPUS         64u
#define ACPI_MAX_IOAPICS      8u
#define ACPI_MAX_ISOS         32u
#define ACPI_MAX_NMIS         16u
#define ACPI_MAX_ROOT_ENTRIES 128u
#define ACPI_MAX_TABLE_SIZE   (256u * 1024u)

/* ACPI error codes (negative on failure). */
#define ACPI_OK              0
#define ACPI_ERR_INVALID    -1
#define ACPI_ERR_SIG        -2
#define ACPI_ERR_CHECKSUM   -3
#define ACPI_ERR_LENGTH     -4
#define ACPI_ERR_TRUNCATED  -5
#define ACPI_ERR_OVERLAP    -6
#define ACPI_ERR_UNMAPPED   -7
#define ACPI_ERR_NOT_FOUND  -8
#define ACPI_ERR_OVERFLOW   -9

typedef struct {
    uint8_t  revision;
    uint32_t length;
    uint64_t rsdt_phys;
    uint64_t xsdt_phys;
    int      use_xsdt;
} AcpiRsdpInfo;

typedef struct {
    uint32_t acpi_uid;
    uint32_t apic_id;
    uint32_t flags;     /* bit 0 = enabled, bit 1 = online-capable */
    uint8_t  is_x2apic;
} AcpiCpuEntry;

typedef struct {
    uint8_t  ioapic_id;
    uint32_t mmio_addr;
    uint32_t gsi_base;
} AcpiIoapicEntry;

typedef struct {
    uint8_t  bus;
    uint8_t  source;    /* ISA IRQ 0..15 */
    uint32_t gsi;
    uint16_t flags;     /* [1:0]=polarity, [3:2]=trigger */
} AcpiIsoEntry;

typedef struct {
    uint32_t acpi_uid;  /* 0xFF (LAPIC) or 0xFFFFFFFF (x2APIC) = all CPUs */
    uint16_t flags;
    uint8_t  lint;      /* 0 or 1 */
    uint8_t  is_x2apic;
} AcpiLapicNmiEntry;

typedef struct {
    int               valid;
    int               has_madt;
    int               has_hpet;
    int               used_xsdt;
    uint8_t           rsdp_rev;
    uint64_t          lapic_phys;
    uint32_t          madt_flags; /* bit 0 = PCAT_COMPAT (dual 8259 PICs present) */
    uint32_t          cpu_count;
    uint32_t          cpu_ignored;
    AcpiCpuEntry      cpus[ACPI_MAX_CPUS];
    uint32_t          ioapic_count;
    AcpiIoapicEntry   ioapics[ACPI_MAX_IOAPICS];
    uint32_t          iso_count;
    AcpiIsoEntry      isos[ACPI_MAX_ISOS];
    uint32_t          nmi_count;
    AcpiLapicNmiEntry nmis[ACPI_MAX_NMIS];
    uint64_t          hpet_phys;
    uint16_t          hpet_min_tick;
    uint8_t           hpet_number;
} AcpiInfo;

/* Pure buffer parsers (used by both live boot discovery and hostile selftests). */
int acpi_validate_rsdp(const uint8_t *buf, size_t avail_len, AcpiRsdpInfo *out);
int acpi_parse_root_sdt(const uint8_t *buf, size_t buf_len, int is_xsdt,
                        uint64_t *out_addrs, uint32_t max_addrs, uint32_t *out_count);
int acpi_parse_madt(const uint8_t *buf, size_t buf_len, AcpiInfo *out);
int acpi_parse_hpet(const uint8_t *buf, size_t buf_len, AcpiInfo *out);

/* Discover and parse firmware ACPI tables from Multiboot2 RSDP tag payloads.
 * Prefers Tag 15 (ACPI 2.0+) over Tag 14 (ACPI 1.0). Never panics on absent/bad ACPI;
 * returns ACPI_OK if valid MADT was discovered, negative error code otherwise. */
int acpi_init(const uint8_t *rsdp2, size_t rsdp2_len,
              const uint8_t *rsdp1, size_t rsdp1_len);

const AcpiInfo *acpi_get_info(void);
#ifdef DIMON_SELFTEST
/* Test helper: attempts acpi_map_window(phys, len), immediately unmaps if temporary MMIO,
 * and returns 0 if mapped or -1 if rejected. */
int acpi_test_map_window(uint64_t phys, size_t len);
#endif

#endif /* DIMON_ARCH_X86_ACPI_H */
