/** @file DaguLogDxe - persist the DaguDebugLib RAM buffer to a file.

  Every two seconds the driver rewrites \\DAGU.LOG on every writable simple
  file system. During bring-up the logfs partition of the tablet is formatted
  FAT16, so a crash leaves the last snapshot on storage where Android can read
  it back with dd.
**/
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/UefiDriverEntryPoint.h>
#include <Library/UefiLib.h>
#include <Library/DebugLib.h>
#include <Library/MemoryAllocationLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/PcdLib.h>
#include <Library/HobLib.h>
#include <Library/PrintLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <DaguLogBuffer.h>

//
// Keep bring-up logging in RELEASE builds: DEBUG() expands to nothing when
// MDEPKG_NDEBUG is set, DebugPrint() is always callable.
//
#undef DEBUG
#define DEBUG(Expression)  DebugPrint Expression

#define DAGU_LOG_FILE_NAME  L"DAGU.LOG"
#define DAGU_LOG_PERIOD     (500 * 1000) /* 100 ns units, 500 ms: flush often before an assert halts dispatch */

STATIC EFI_EVENT  mTimerEvent = NULL;

//
// Values parsed from the bootloader device tree, repeated on the console so the
// last screen keeps them after the boot manager stops printing.
//
STATIC UINT64  mBootX0      = 0;
STATIC UINT32  mFdtTotal    = 0;
STATIC UINT64  mInitrdStart = 0;
STATIC UINT64  mInitrdEnd   = 0;
STATIC UINT32  mSummaryTick = 0;

//
// Diagnostic HOB published by the SEC patch: the raw bootloader x0.
//
STATIC CONST EFI_GUID  mSecEntryArgRawHobGuid = {
  0x5B2C7D14, 0x3E86, 0x4A51, { 0x9C, 0x2B, 0x7D, 0x40, 0xE8, 0x15, 0x63, 0xA9 }
};

STATIC
UINT32
DaguBe32 (
  IN CONST UINT8  *P
  )
{
  return ((UINT32)P[0] << 24) | ((UINT32)P[1] << 16) | ((UINT32)P[2] << 8) | (UINT32)P[3];
}

STATIC
VOID
DaguReportBootFdt (
  VOID
  )
{
  EFI_HOB_GUID_TYPE  *Hob;
  UINT64             Dtb;
  CONST UINT8        *D;
  UINT32             Total;
  UINT32             OffStruct;
  UINT32             OffStrings;
  CONST UINT8        *P;
  CONST UINT8        *Strings;
  INT32              Depth;

  Hob = GetFirstGuidHob (&mSecEntryArgRawHobGuid);
  if (Hob == NULL) {
    DEBUG ((DEBUG_ERROR, "DAGULOG: no raw entry argument HOB\n"));
    return;
  }

  Dtb = ReadUnaligned64 ((CONST UINT64 *)GET_GUID_HOB_DATA (Hob));
  mBootX0 = Dtb;
  DEBUG ((DEBUG_ERROR, "DAGULOG: bootloader x0 0x%lx\n", Dtb));
  if ((Dtb == 0) || ((Dtb & 3) != 0)) {
    return;
  }

  D = (CONST UINT8 *)(UINTN)Dtb;
  if (DaguBe32 (D) != 0xD00DFEED) {
    DEBUG ((DEBUG_ERROR, "DAGULOG: x0 is not an FDT (0x%x)\n", DaguBe32 (D)));
    return;
  }

  Total      = DaguBe32 (D + 4);
  mFdtTotal  = Total;
  OffStruct  = DaguBe32 (D + 8);
  OffStrings = DaguBe32 (D + 12);
  DEBUG ((DEBUG_ERROR, "DAGULOG: FDT totalsize 0x%x struct 0x%x strings 0x%x\n", Total, OffStruct, OffStrings));

  P       = D + OffStruct;
  Strings = D + OffStrings;
  Depth   = 0;
  for ( ; ; ) {
    UINT32 Token = DaguBe32 (P);
    P += 4;

    if (Token == 1) {
      CONST CHAR8 *Name = (CONST CHAR8 *)P;
      UINTN       Len   = AsciiStrLen (Name) + 1;
      if (Depth <= 1) {
        DEBUG ((DEBUG_ERROR, "DAGULOG: fdt node %a\n", Name));
      }
      P += (Len + 3) & ~3U;
      Depth++;
    } else if (Token == 2) {
      Depth--;
    } else if (Token == 3) {
      UINT32       Len     = DaguBe32 (P);
      UINT32       NameOff = DaguBe32 (P + 4);
      CONST UINT8  *Value  = P + 8;
      CONST CHAR8  *Name   = (CONST CHAR8 *)(Strings + NameOff);

      if ((AsciiStrCmp (Name, "linux,initrd-start") == 0) || (AsciiStrCmp (Name, "linux,initrd-end") == 0)) {
        UINT64 V64 = 0;
        UINT32 V32 = 0;
        if (Len == 8) {
          V64 = ((UINT64)DaguBe32 (Value) << 32) | DaguBe32 (Value + 4);
        } else if (Len == 4) {
          V64 = DaguBe32 (Value);
        }
        if (AsciiStrCmp (Name, "linux,initrd-start") == 0) {
          mInitrdStart = V64;
        } else {
          mInitrdEnd = V64;
        }
        DEBUG ((DEBUG_ERROR, "DAGULOG: /chosen %a len %u 0x%lx/0x%x\n", Name, Len, V64, V32));
      }
      P = Value + ((Len + 3) & ~3U);
    } else if (Token == 4) {
      continue;
    } else {
      break;
    }
  }
}


STATIC
VOID
WriteSnapshot (
  IN EFI_FILE_PROTOCOL  *Root,
  IN CONST CHAR8        *Text,
  IN UINTN               Length
  )
{
  EFI_STATUS         Status;
  EFI_FILE_PROTOCOL  *File = NULL;
  CHAR8              Line[80];
  UINTN              LineLength;
  UINTN              Remaining;
  UINTN              Written;
  UINT8              *Cursor;

  Status = Root->Open (Root, &File, DAGU_LOG_FILE_NAME, EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
  if (!EFI_ERROR (Status)) {
    File->Delete (File);
  }

  Status = Root->Open (Root, &File, DAGU_LOG_FILE_NAME,
                       EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE | EFI_FILE_MODE_CREATE, 0);
  if (EFI_ERROR (Status)) {
    return;
  }

  LineLength = AsciiSPrint (Line, sizeof (Line), "=== DAGU UEFI log, %u bytes ===\n", (UINT32)Length);
  Written    = LineLength;
  File->Write (File, &Written, Line);

  Cursor    = (UINT8 *)Text;
  Remaining = Length;
  while (Remaining > 0) {
    Written = Remaining;
    Status  = File->Write (File, &Written, Cursor);
    if (EFI_ERROR (Status) || (Written == 0)) {
      break;
    }
    Cursor    += Written;
    Remaining -= Written;
  }

  File->Flush (File);
  File->Close (File);
}

STATIC
VOID
FlushLog (
  VOID
  )
{
  EFI_STATUS                     Status;
  EFI_HANDLE                     *Handles = NULL;
  UINTN                          Count    = 0;
  UINTN                          Index;
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs;
  EFI_FILE_PROTOCOL              *Root;
  DAGU_LOG_HEADER                *Header;
  UINT64                         Base;
  UINT32                         Size;

  Base = FixedPcdGet64 (PcdDaguLogBufferBase);
  Size = FixedPcdGet32 (PcdDaguLogBufferSize);
  if ((Base == 0) || (Size <= sizeof (DAGU_LOG_HEADER))) {
    return;
  }

  Header = (DAGU_LOG_HEADER *)(UINTN)Base;
  if ((Header->Magic != DAGU_LOG_MAGIC) || (Header->Used == 0) || (Header->Used > Header->Size)) {
    return;
  }

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status)) {
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    Status = gBS->HandleProtocol (Handles[Index], &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs);
    if (EFI_ERROR (Status)) {
      continue;
    }
    Status = Fs->OpenVolume (Fs, &Root);
    if (EFI_ERROR (Status)) {
      continue;
    }
    WriteSnapshot (Root, (CONST CHAR8 *)(Header + 1), Header->Used);
    Root->Close (Root);
  }

  FreePool (Handles);
}

//
// Read-only UFS probe. The SM8250 offsets come from Linux gcc-sm8250.c: every UFS
// clock branch there sits 8 to 24 bytes below the SM8550 value ShengUfs ships, so the
// SM8550 constants would read the wrong registers. Nothing is written: if the GDSC and
// the AXI branch look alive, the controller registers are read once and printed.
//
#define DAGU_GCC_BASE            0x00100000U
#define DAGU_GCC_UFS_PHY_GDSCR   0x77004U
#define DAGU_GCC_UFS_PHY_AXI     0x77010U
#define DAGU_GCC_UFS_PHY_AHB     0x77018U
#define DAGU_GCC_UFS_PHY_TX0     0x7701cU
#define DAGU_GCC_UFS_PHY_RX0     0x77020U
#define DAGU_GCC_UFS_PHY_UNIPRO  0x7705cU
#define DAGU_GCC_UFS_PHY_ICE     0x77064U
#define DAGU_GCC_UFS_PHY_AUX     0x7709cU
#define DAGU_UFS_HC_BASE         0x01d84000U

STATIC
VOID
DaguProbeUfs (
  VOID
  )
{
  volatile UINT32  *Gcc;
  volatile UINT32  *Hc;
  UINT32           Gdsc, Axi, Ahb, Tx, Rx, Unipro, Ice, Aux;
  UINT32           Cap, Ver, Is, Hcs, Hce, Utrlba;
  BOOLEAN          Powered, BusClocks;

  Cap = Ver = Is = Hcs = Hce = Utrlba = 0;
  Gcc = (volatile UINT32 *)(UINTN)DAGU_GCC_BASE;

  Gdsc   = Gcc[DAGU_GCC_UFS_PHY_GDSCR / 4];
  Axi    = Gcc[DAGU_GCC_UFS_PHY_AXI / 4];
  Ahb    = Gcc[DAGU_GCC_UFS_PHY_AHB / 4];
  Tx     = Gcc[DAGU_GCC_UFS_PHY_TX0 / 4];
  Rx     = Gcc[DAGU_GCC_UFS_PHY_RX0 / 4];
  Unipro = Gcc[DAGU_GCC_UFS_PHY_UNIPRO / 4];
  Ice    = Gcc[DAGU_GCC_UFS_PHY_ICE / 4];
  Aux    = Gcc[DAGU_GCC_UFS_PHY_AUX / 4];

  // GDSCR bit31 is PWR_ON; CBCR bit31 is CLK_OFF. A branch with bit0 set but
  // bit31 also set is hardware gated and wakes on access, which is normal.
  Powered   = (BOOLEAN)((Gdsc & 0x80000000U) != 0);
  BusClocks = (BOOLEAN)(((Axi & 0x80000000U) == 0) && ((Axi & 0x1U) != 0));

  if (Powered && BusClocks) {
    Hc = (volatile UINT32 *)(UINTN)DAGU_UFS_HC_BASE;
    Cap    = Hc[0x00 / 4];
    Ver    = Hc[0x08 / 4];
    Is     = Hc[0x20 / 4];
    Hcs    = Hc[0x30 / 4];
    Hce    = Hc[0x34 / 4];
    Utrlba = Hc[0x50 / 4];
  }

  DEBUG ((
    DEBUG_ERROR,
    "UFS: gdsc=%08x axi=%08x ahb=%08x unipro=%08x\n"
    "UFS: tx0=%08x rx0=%08x ice=%08x aux=%08x\n"
    "UFS: powered=%u bus=%u cap=%08x ver=%08x\n"
    "UFS: is=%08x hcs=%08x hce=%08x utrlba=%08x\n",
    Gdsc, Axi, Ahb, Unipro, Tx, Rx, Ice, Aux,
    (UINT32)Powered, (UINT32)BusClocks, Cap, Ver, Is, Hcs, Hce, Utrlba
    ));
}

STATIC
VOID
EFIAPI
DaguLogTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  FlushLog ();

  //
  // Keep a one-line summary on the console after the boot manager goes quiet.
  //
  // dagu: print the bootloader summary exactly once. It used to repeat every two
  // seconds, which flooded the Advanced Logger ring and hid every other line.
  if (++mSummaryTick == 1) {
    DEBUG ((
      DEBUG_ERROR,
      "DAGU: x0=0x%lx dt=0x%x initrd=0x%lx-0x%lx\n",
      mBootX0,
      mFdtTotal,
      mInitrdStart,
      mInitrdEnd
      ));
    DaguProbeUfs ();
  }
}

EFI_STATUS
EFIAPI
DaguLogDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

  DaguReportBootFdt ();

  //
  // Write the log accumulated so far immediately: a crash right after dispatch
  // must not lose everything that happened before the first timer tick.
  //
  FlushLog ();

  Status = gBS->CreateEvent (EVT_TIMER | EVT_NOTIFY_SIGNAL, TPL_CALLBACK, DaguLogTimer, NULL, &mTimerEvent);
  if (EFI_ERROR (Status)) {
    return Status;
  }

  return gBS->SetTimer (mTimerEvent, TimerPeriodic, DAGU_LOG_PERIOD);
}
