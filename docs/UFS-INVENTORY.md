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
