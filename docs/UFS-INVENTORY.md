# UFS hardware inventory: dagu (SM8250-AC)

Read from the tablet own device tree (`/tmp/stock.dts`, decompiled from `inputs/stock.fdt`)
rather than from a reference board. Everything the ShengUfs port needs to be checked
against is here.

## Controller: `ufshc@1d84000`

| Property | Value |
| --- | --- |
| compatible | `qcom,ufshc` |
| reg | `0x1d84000` + `0x3000`, and `0x1d90000` + `0x8000` (ICE) |
| reg-names | `ufs_mem`, `ufs_ice` |
| interrupts | `<0 0x109 4>` = GIC SPI 265, level high |
| phys | `ufsphy_mem` |
| lanes-per-direction | 2 |
| resets | GCC index `0x21`, name `core_reset` |
| hsg4_synclength | `0x145004f` |

### Clocks

| clock-names | provider | index | frequency range (Hz) |
| --- | --- | --- | --- |
| `core_clk` | gcc | `0xa7` | 37,500,000 - 300,000,000 |
| `bus_aggr_clk` | gcc | `0x06` | - |
| `iface_clk` | gcc | `0xa6` | - |
| `core_clk_unipro` | gcc | `0xb3` | 37,500,000 - 300,000,000 |
| `core_clk_ice` | gcc | `0xaa` | 37,500,000 - 300,000,000 |
| `ref_clk` | rpmh | `0x00` | - |
| `tx_lane0_sync_clk` | gcc | `0xb2` | - |
| `rx_lane0_sync_clk` | gcc | `0xb0` | - |
| `rx_lane1_sync_clk` | gcc | `0xb1` | - |

## PHY: `ufsphy_mem@1d87000`

| Property | Value |
| --- | --- |
| compatible | `qcom,ufs-phy-qmp-v4` |
| reg | `0x1d87000` + `0xe00`, and `0x1d90000` + `0x8000` (ICE) |
| reg-names | `phy_mem`, `ufs_ice` |
| lanes-per-direction | 2 |
| clocks | `ref_clk_src` (rpmh 0), `ref_aux_clk` (gcc `0xad`) |
| supplies | `vdda-phy`, `vdda-pll` (both always-on or regulator driven) |

## How this differs from the SM8550 reference in ShengUfs

ShengUfs documents SM8550 as host `0x01d84000/0x3000` and PHY `0x01d80000/0x2000`, with
GCC at `0x00100000` and apps-SMMU stream `0x60`. On dagu:

| Resource | SM8550 reference | dagu / SM8250 |
| --- | --- | --- |
| UFS host | `0x01d84000` / `0x3000` | `0x1d84000` / `0x3000` (same) |
| UFS PHY | `0x01d80000` / `0x2000` | **`0x1d87000` / `0xe00`** (different base and size) |
| Clock controller | GCC `0x00100000` | gcc at the SM8250 offset, need to confirm from the SoC dtsi |
| SMMU stream | `0x60` | **to be confirmed** |
| ICE | not listed | `0x1d90000` / `0x8000` |
| PHY compatible | SM8550 naming | `qcom,ufs-phy-qmp-v4` |

## Board wiring that is still missing

The SM8250 common dtsi already declares both nodes but leaves them `status = "disabled"`
and carries only `reg`:

```
ufs: ufshc@1d84000 { compatible = "qcom,sm8250-ufshc", "qcom,ufshc"; reg = <0 0x1d84000 0 0x3000>; status = "disabled"; };
ufsphy: phy@1d87000 { compatible = "qcom,sm8250-qmp-ufs-phy"; reg = <0 0x1d87000 0 0x1000>; status = "disabled"; };
```

To let a driver reach the hardware, `dts/dagu.dts` has to enable them and add the clocks,
resets, interrupt and PHY link listed above. That is the first concrete task.

## Next steps

1. Extend `dts/dagu.dts` with the full `ufshc` and `ufsphy` nodes (clocks from the GCC
   provider, reset `0x21`, GIC SPI 265, `phys` link).
2. Fetch ShengUfs and diff its SM8550 constants against the table above.
3. Decide the SMMU stream ID from the SoC dtsi iommu entries.
4. Add the `ShengUfs` component to `board.toml` and the kernel flags it needs.

## SM8250 GCC offsets, measured from Linux gcc-sm8250.c

The ShengUfs constants are SM8550 and cannot be reused: every UFS clock branch sits at a
different offset. Values below are the `halt_reg` (CBCR) of each branch in
`drivers/clk/qcom/gcc-sm8250.c`, which is what a branch enable/disable has to touch.

| Clock | SM8550 (ShengUfs) | **SM8250 (dagu)** |
| --- | --- | --- |
| gcc_ufs_phy_axi_clk | 0x77018 | **0x77010** |
| gcc_ufs_phy_ahb_clk | 0x77024 | **0x77018** |
| gcc_ufs_phy_tx_symbol_0_clk | 0x77028 | **0x7701c** |
| gcc_ufs_phy_rx_symbol_0_clk | 0x7702c | **0x77020** |
| gcc_ufs_phy_unipro_core_clk | 0x77068 | **0x7705c** |
| gcc_ufs_phy_ice_core_clk | 0x77074 | **0x77064** |
| gcc_ufs_phy_phy_aux_clk | 0x770b0 | **0x7709c** |
| gcc_ufs_phy_rx_symbol_1_clk | 0x770cc | **0x770b8** |
| gcc_aggre_ufs_phy_axi_clk | 0x770e4 | **0x770cc** |
| gcc_ufs_phy_gdsc | 0x77004 | **0x77004** (same) |

Clock source PLL configuration on SM8250:

| Item | Value |
| --- | --- |
| `gcc_ufs_phy_axi_clk_src` cmd_rcgr | `0x77024` |
| supported rates | 25, 37.5, 75, 150, 300 MHz (GPLL0 based) |
| `gcc_ufs_phy_ice_core_clk_src` | RCG, see the driver for cmd_rcgr |
| `gcc_ufs_phy_phy_aux_clk_src` | RCG, see the driver for cmd_rcgr |

Unchanged between the two SoCs:

| Item | Value |
| --- | --- |
| UFS host base / size | `0x1d84000` / `0x3000` |
| UFS PHY GDSCR | `0x77004` |
| Branch enable bit | bit 0 |

Different and needing per-board values:

| Item | SM8550 | dagu |
| --- | --- | --- |
| PHY base / size | `0x1d80000` / `0x2000` | **`0x1d87000` / `0xe00`** |
| PHY compatible | SM8550 QMP | **`qcom,ufs-phy-qmp-v4`** |
| ICE region | not listed | `0x1d90000` / `0x8000` |
| GIC interrupt | - | SPI 265 (`<0 0x109 4>`) |
| GCC reset index | - | `0x21`, name `core_reset` |
| lanes per direction | - | 2 |

## Work estimate

| Step | Effort | Risk |
| --- | --- | --- |
| Fill the `dts/dagu.dts` UFS nodes with the clocks/reset/interrupt above | 30 min | low |
| Fork ShengUfs constants into an SM8250 variant (clock offsets, PHY base and QMP version) | 1-2 h | medium: the PHY init sequence is version specific |
| SMMU stream ID and context bank | 1 h | medium: must match the SoC iommu entries |
| Add the component to board.toml plus kernel flags | 30 min | low |
| First read of block 0 through the driver | open ended | high: this is where hardware surprises appear |

## What has to be proven first

Before any of the above is worth doing, one question decides the design: **does the
controller come up at all on SM8250 with the SM8550 register model?** A cheap test is to
map the host registers, read HCS and the version register, and print them. If those values
look sane (a UFSHCI 3.0 style version word), the rest is configuration work. If the read
faults or returns nonsense, the controller needs a different init sequence and the
estimate above is wrong.
