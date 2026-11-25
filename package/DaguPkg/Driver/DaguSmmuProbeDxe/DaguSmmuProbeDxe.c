/** @file DaguSmmuProbeDxe - read the GPU SMMU and one TBU at UEFI time, then stop.

  Every XNU-side experiment ends at the same place: the GPU SMMU's TBU answers no
  translation and forwards no traffic, not even a bypassed transaction. This driver
  asks the question one level earlier, in the boot chain that Android and UniXNU share:
  is the data path already dead here?

  It runs after the boot services are up (Depex on gEfiBdsArchProtocolGuid, so a console
  exists), reads only - plus the TBU ECATS trigger - and halts so the screen keeps the
  result. If no console is present it returns without halting, so a board without text
  output still boots.
**/
#include <Uefi.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseLib.h>
#include <Library/PrintLib.h>
#include <Library/DebugLib.h>

#define SMMU_BASE  0x03DA0000ULL
#define TBU0_BASE  0x03DC5000ULL
#define GPUCC      0x03D90000ULL

STATIC BOOLEAN mHasConsole = FALSE;

STATIC VOID Pr(CONST CHAR16 *Text)
{
    if (mHasConsole) {
        gST->ConOut->OutputString(gST->ConOut, (CHAR16 *)Text);
    }
    DEBUG((DEBUG_ERROR, "%s", Text));
}

STATIC VOID Show(CONST CHAR16 *Label, UINT32 Value)
{
    CHAR16 Buffer[96];
    UnicodeSPrint(Buffer, sizeof(Buffer), L"%s0x%08x\r\n", Label, Value);
    Pr(Buffer);
}

STATIC UINT32 Rd(UINT64 Address) { return *(volatile UINT32 *)(UINTN)Address; }
STATIC VOID   Wr(UINT64 Address, UINT32 Value) { *(volatile UINT32 *)(UINTN)Address = Value; }


/* One TBU ECATS translation, sequenced as arm-smmu.c:6236-6316. Reports whether the
 * engine answered and what it returned, so the same code can drive the GPU's TBU and,
 * as a control, the applications SMMU's TBU - a control that returns a fault proves the
 * sequence is right and that a hang is the TBU's own state. */
STATIC VOID Ecats(UINT64 Base, UINT32 Sid, CONST CHAR16 *Tag)
{
    CHAR16 TagBuf[32];
    UINT32 ack = 0;
    UINTN  spin;

    UnicodeSPrint(TagBuf, sizeof(TagBuf), L"DaguSmmuProbe: %s ", Tag);

    Wr(Base + 0x00, (Rd(Base + 0x00) & ~0x3FFu) | (Sid & 0x3FFu));
    Wr(Base + 0x08, 0x60000000u);
    Wr(Base + 0x0C, 0);
    Wr(Base + 0x30, 0);
    Wr(Base + 0x34, 0xFF0);
    Wr(Base + 0x18, 0xFDu);
    Wr(Base + 0x1C, 0);

    for (spin = 0; spin < 20000; ++spin) {
        ack = Rd(Base + 0x20);
        if ((ack & 1u) == 0u) {
            break;
        }
        gBS->Stall(10);
    }

    {
        CHAR16 Buffer[96];
        UnicodeSPrint(Buffer, sizeof(Buffer), L"%sack=0x%08x lo=0x%08x hi=0x%08x spins=%u\r\n",
                      TagBuf, ack, Rd(Base + 0x28), Rd(Base + 0x2C), (UINT32)spin);
        Pr(Buffer);
    }
}

EFI_STATUS EFIAPI DaguSmmuProbeEntry(EFI_HANDLE Image, EFI_SYSTEM_TABLE *SystemTable)
{

    /* The screen is not a channel here: this firmware routes DebugLib into the
     * Advanced Logger, so every line below is readable from Tools -> Advanced Logger
     * in the menu. ConOut is used only when it happens to exist. */
    mHasConsole = (BOOLEAN)(gST != NULL && gST->ConOut != NULL);

    Pr(L"\r\nDaguSmmuProbe: start\r\n");
    gBS->Stall(1000000);

    /* Power the GPU's CX domain the way the XNU kit does (GPUCC: CX GDSC, then the AHB,
     * CX GMU, CXO and SMMU-vote branches, then the GCC GPU clocks and the GPLL0 vote).
     * At UEFI time the TBU reads back 0 because the domain is off, so a translation test
     * means nothing until this runs. Doing it here, before any SMMU context work, is what
     * separates "the boot chain never had it" from "the XNU side breaks it". */
    Pr(L"DaguSmmuProbe: powering CX\r\n");
    {
        UINT32 v;
        v = Rd(GPUCC + 0x106C);                       /* CX_GDSCR */
        Wr(GPUCC + 0x106C, v & ~1u);                  /* SW_COLLAPSE = 0 */
        gBS->Stall(1000);
        Show(L"DaguSmmuProbe: cx_gdscr= ", Rd(GPUCC + 0x106C));
        Wr(GPUCC + 0x1078, Rd(GPUCC + 0x1078) | 1u);  /* gpu_cc_ahb_clk */
        Wr(GPUCC + 0x5000, Rd(GPUCC + 0x5000) | 1u);  /* smmu vote clk */
        Wr(GPUCC + 0x1098, Rd(GPUCC + 0x1098) | 1u);  /* cx_gmu_clk */
        Wr(GPUCC + 0x109C, Rd(GPUCC + 0x109C) | 1u);  /* cxo_clk */
        Wr(0x171000u + 0x004u, Rd(0x171000u + 0x004u) | 1u);  /* gpu_cfg_ahb_clk */
        Wr(0x171000u + 0x00Cu, Rd(0x171000u + 0x00Cu) | 1u);  /* gpu_memnoc_gfx */
        Wr(0x171000u + 0x154u, Rd(0x171000u + 0x154u) | 1u);  /* ddrss_gpu_axi  */
        Wr(0x152000u, Rd(0x152000u) | (1u << 15) | (1u << 16)); /* GPLL0 votes */
        gBS->Stall(2000);
        Show(L"DaguSmmuProbe: cc_ahb   = ", Rd(GPUCC + 0x1078));
        Show(L"DaguSmmuProbe: smmu_vote= ", Rd(GPUCC + 0x5000));
        Show(L"DaguSmmuProbe: cx_gmu   = ", Rd(GPUCC + 0x1098));
    }
    gBS->Stall(500000);

    Pr(L"DaguSmmuProbe: reading sCR0 now\r\n");
    Show(L"DaguSmmuProbe: sCR0    = ", Rd(SMMU_BASE + 0x00));
    gBS->Stall(500000);
    Show(L"DaguSmmuProbe: sACR    = ", Rd(SMMU_BASE + 0x10));
    gBS->Stall(500000);
    Show(L"DaguSmmuProbe: sGFSR   = ", Rd(SMMU_BASE + 0x48));
    gBS->Stall(500000);
    Show(L"DaguSmmuProbe: tbu halt= ", Rd(TBU0_BASE + 0x00));
    gBS->Stall(500000);

    Pr(L"DaguSmmuProbe: triggering ECATS on GPU tbu\r\n");
    Ecats(TBU0_BASE, 5u, L"gpu");
    Pr(L"DaguSmmuProbe: done (see Tools -> Advanced Logger)\r\n");
    return EFI_SUCCESS;
}
