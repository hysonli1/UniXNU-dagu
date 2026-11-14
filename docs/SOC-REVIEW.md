# SM8250 common review (FFT-infra/UniXNU-sm8250-common @ 166235ec2480ff0992627b7aafa15c65ce6b4efa)

Reviewed against the stock FDT of this tablet (docs/STOCK-FDT-ANALYSIS.md).

## DTSI
- Matches stock: 8 CPU MPIDRs 0x0..0x700, GICv3 0x17a00000+0x10000 and 0x17a60000+0x100000, redistributor stride 0x20000, PSCI smc, UFS host 0x1d84000+0x3000.
- Differs from stock: GIC #interrupt-cells is 4 here, stock uses 3; UFS PHY length 0x1000 here, stock 0xe00; ICE 0x1d90000+0x8000 missing; CPU compatible is arm,cortex-a55/a77, stock is qcom,kryo; no unixnu,cluster-type tags.
- Origin: derived from upstream Linux sm8250.dtsi (5b0764a5), not from the Xiaomi stock tree.
- Scope: CPU, GIC, timer rate, UFS, GPU, GMU, SMMU and QUPv3 ranges only. configs/sm8250.config enables no native driver.

## Patches
- native-smp-secondary.patch: MAX_CPUS 4 to 8; start.s takes the CPU number from MPIDR bits 15:0 for BCM2837, needed because kona numbers cores in Affinity1. Comments mention SM8550; the logic still applies.
- native-smp-type-clusters.patch: Edge scheduler with one E and one P cluster, driven by unixnu,cluster-type. Without the property there is one cluster and behaviour is unchanged. Risky for early bring-up: leave cluster-type unset for the first boot.
- Both target XNU 10063. Whether they apply to ipados-17.7.11-21H461 is unknown until unixnu fetch/status applies them.

## Decisions
- DRAM: only bank 1, 0xc0000000 + 0x1c0000000 (user decision).
- cluster-type tags stay out of the first boot DTS.
- Open: the interrupt-cells mismatch must be settled before wiring any peripheral interrupt.
