#ifndef DIMON_ARCH_X86_APIC_H
#define DIMON_ARCH_X86_APIC_H

#include <stdint.h>
#include "acpi.h"

/* Hardware interrupt vector assignments (0x20..0xFF). */
#define APIC_VEC_IRQ0_PIT    0x20u
#define APIC_VEC_IRQ1_KBD    0x21u
#define APIC_VEC_IRQ12_MOUSE 0x2Cu
#define APIC_VEC_IRQ14_ATA0  0x2Eu
#define APIC_VEC_IRQ15_ATA1  0x2Fu
#define APIC_VEC_LAPIC_TIMER 0x30u
#define APIC_VEC_SPURIOUS    0xFFu

/* Local APIC register offsets (xAPIC MMIO; x2APIC MSR = 0x800 + (reg >> 4)). */
#define LAPIC_REG_ID         0x020u
#define LAPIC_REG_VER        0x030u
#define LAPIC_REG_TPR        0x080u
#define LAPIC_REG_EOI        0x0B0u
#define LAPIC_REG_SVR        0x0F0u
#define LAPIC_REG_ESR        0x280u
#define LAPIC_REG_LVT_TIMER  0x320u
#define LAPIC_REG_LVT_THERM  0x330u
#define LAPIC_REG_LVT_PERF   0x340u
#define LAPIC_REG_LVT_LINT0  0x350u
#define LAPIC_REG_LVT_LINT1  0x360u
#define LAPIC_REG_LVT_ERROR  0x370u
#define LAPIC_REG_TMR_ICR    0x380u
#define LAPIC_REG_TMR_CCR    0x390u
#define LAPIC_REG_TMR_DCR    0x3E0u

/* Initialize BSP LAPIC (xAPIC MMIO UC or x2APIC MSR), IOAPIC ISA routing with
 * MADT overrides, mask both 8259 PICs completely, and calibrate/start the
 * 1000 Hz periodic LAPIC timer against HPET (preferred) or PIT channel 2.
 * Returns 0 on success, -1 if MADT or APIC is unavailable (caller uses PIC fallback). */
int      apic_init(const AcpiInfo *acpi);

int      apic_is_active(void);
int      apic_is_x2apic(void);
uint32_t lapic_id(void);
void     lapic_eoi(void);

uint32_t apic_x2apic_msr_for_reg(uint32_t reg_offset);
uint32_t apic_timer_ticks_per_ms(void);
const char *apic_timer_calib_source(void);
int      apic_validate_ioapic_ranges(const uint32_t *gsi_bases, const uint32_t *pins, uint32_t count);
int      apic_validate_ioapic_dest(uint32_t dest_apic_id);

#ifdef DIMON_SELFTEST
#define APIC_FAULT_NONE       0
#define APIC_FAULT_IOAPIC_MAP 1
#define APIC_FAULT_ROUTE      2
#define APIC_FAULT_CALIB      3
void     apic_set_fault_inject(int mode);
#endif

#endif /* DIMON_ARCH_X86_APIC_H */
