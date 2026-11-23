/** @file DaguLogDxe - persist the DaguDebugLib RAM buffer to a file.

  Every two seconds the driver rewrites \\DAGU.LOG on every writable simple
  file system. During bring-up the logfs partition of the tablet is formatted
  FAT16, so a crash leaves the last snapshot on storage where Android can read
  it back with dd.
**/
#include <Uefi.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/BlockIo.h>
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

//
// Raw LBA mirror of the Advanced Logger ring: the ring starts at
// PcdAdvancedLoggerBase (8 MiB), its first 4 MiB go into the last 4 MiB of the
// 8 MiB logfs partition.  See DaguDumpRawRing() for the recovery command.
//
#define DAGU_RAW_RING_BYTES  (4u * 1024u * 1024u)
#define DAGU_LOGFS_BYTES     (8u * 1024u * 1024u)

STATIC EFI_EVENT  mTimerEvent = NULL;
STATIC UINTN      mRawDumpTick = 0;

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


//
// Minimal UTP command issue, enough to prove the controller accepts a command
// and returns data. Layouts follow the UFSHCI 3.0 spec and match what ShengUfs
// uses: a UTRD at 0x50, an upstream UPIU plus response UPIU plus PRDT in one
// aligned block of memory, and polling on UTRLDBR/IS instead of interrupts.
//
#define DAGU_UFS_UTRLBA    0x50
#define DAGU_UFS_UTRLBAU   0x54
#define DAGU_UFS_UTRLDBR   0x58
#define DAGU_UFS_UTRLRSR   0x60
#define DAGU_UFS_IS        0x20
#define DAGU_UFS_HCS       0x30

#define DAGU_UCD_RSP_OFF   0x200
#define DAGU_UCD_PRDT_OFF  0x400
#define DAGU_UCD_SIZE      0x1000

STATIC
VOID
DaguUfsRead (
  VOID
  )
{
  volatile UINT32  *Hc;
  UINT8            *Ucd;
  UINT32           *W;
  UINT64           UcdPhys;
  UINT32           Cap, Guard, Hcs;
  UINT32           Ocs, Rsp, Sense;
  UINT8            *Cmd;
  UINT8            *RspUpiu;
  UINT32           *Prdt;
  UINT8            *Data;
  UINT64           DataPhys;

  //
  // Disabled: the first attempt greyed out the panel and rebooted. The UTRD carries
  // a UCD address taken from AllocateAlignedPages, which is only valid for DMA if
  // that memory really is identity mapped. Until the physical address is proven,
  // issuing the command risks the controller writing somewhere it should not.
  //
  if (TRUE) {
    DEBUG ((DEBUG_ERROR, "UFSX: command issue disabled pending a DMA address check\n"));
    return;
  }

  Hc  = (volatile UINT32 *)(UINTN)DAGU_UFS_HC_BASE;
  Cap = Hc[0x00 / 4];
  Hcs = Hc[DAGU_UFS_HCS / 4];

  // The controller must be enabled and able to run a request list.
  if ((Hc[0x34 / 4] & 0x1U) == 0) {
    DEBUG ((DEBUG_ERROR, "UFSX: controller not enabled (HCE=0)\n"));
    return;
  }

  Ucd = AllocateAlignedPages (EFI_SIZE_TO_PAGES (DAGU_UCD_SIZE), DAGU_UCD_SIZE);
  if (Ucd == NULL) {
    DEBUG ((DEBUG_ERROR, "UFSX: UCD allocation failed\n"));
    return;
  }
  ZeroMem (Ucd, DAGU_UCD_SIZE);
  UcdPhys = (UINT64)(UINTN)Ucd;   // identity mapped at this stage

  Data = AllocateAlignedPages (EFI_SIZE_TO_PAGES (4096), 4096);
  if (Data == NULL) {
    FreeAlignedPages (Ucd, EFI_SIZE_TO_PAGES (DAGU_UCD_SIZE));
    DEBUG ((DEBUG_ERROR, "UFSX: data allocation failed\n"));
    return;
  }
  ZeroMem (Data, 4096);
  DataPhys = (UINT64)(UINTN)Data;

  // ---- upstream UPIU: INQUIRY, 36 bytes expected ----
  Cmd = Ucd;
  ZeroMem (Cmd, 32);
  Cmd[0]  = 0x01;             // transaction code: UTP command
  Cmd[1]  = 0x00;             // flags
  Cmd[2]  = 0x00;             // LUN
  Cmd[3]  = 0x01;             // task tag
  Cmd[4]  = 0x00;
  Cmd[5]  = 0x00;             // expected data transfer length (low byte)
  Cmd[6]  = 0x00;
  Cmd[7]  = 0x00;             // expected data transfer length (high byte)
  Cmd[8]  = 0x00;             // EHS length
  Cmd[9]  = 0x00;
  Cmd[10] = 0x00; Cmd[11] = 0x00;
  Cmd[12] = 0x00;             // CDB[0]
  Cmd[13] = 0x00;
  Cmd[14] = 0x00;
  Cmd[15] = 0x00;
  // UPIU header is 32 bytes; CDB starts at offset 16
  Cmd[16] = 0x12;             // INQUIRY
  Cmd[17] = 0x00;
  Cmd[18] = 0x00;             // page code
  Cmd[19] = 0x00;
  Cmd[20] = 36;               // allocation length
  Cmd[21] = 0x00;
  // expected transfer length, big-endian, at offset 5..7
  Cmd[5] = 0x00; Cmd[6] = 0x00; Cmd[7] = 36;

  // ---- PRDT: one entry pointing at the data buffer ----
  Prdt = (UINT32 *)(Ucd + DAGU_UCD_PRDT_OFF);
  Prdt[0] = (UINT32)DataPhys;
  Prdt[1] = (UINT32)(DataPhys >> 32);
  Prdt[2] = 0;
  Prdt[3] = 36 - 1;           // size - 1

  // ---- UTRD ----
  W = (UINT32 *)(Ucd + 0x800);   // UTRD placed after PRDT area
  ZeroMem (W, 40);
  W[0] = 0x00000000U;          // no interrupt, direction from device = data in
  W[0] |= (2U << 25);          // data direction: device to host
  W[1] = 0;
  W[2] = 0x0fU;                // OCS reset value
  W[3] = 0;
  W[4] = (UINT32)UcdPhys;      // UCD base
  W[5] = (UINT32)(UcdPhys >> 32);
  W[6] = (512U >> 2) | ((DAGU_UCD_RSP_OFF >> 2) << 16);
  W[7] = 1U | ((DAGU_UCD_PRDT_OFF >> 2) << 16);
  W[8] = 0;
  W[9] = 0;

  // ---- stop the firmware list, point at ours, start it ----
  Guard = Hc[DAGU_UFS_UTRLDBR / 4];
  DEBUG ((DEBUG_ERROR, "UFSX: cap=%08x hcs=%08x doorbell_before=%08x\n", Cap, Hcs, Guard));

  Hc[DAGU_UFS_UTRLRSR / 4] = 0;
  Hc[DAGU_UFS_UTRLBA / 4]  = (UINT32)((UINT64)(UINTN)W);
  Hc[DAGU_UFS_UTRLBAU / 4] = (UINT32)(((UINT64)(UINTN)W) >> 32);
  Hc[DAGU_UFS_UTRLRSR / 4] = 1;
  Hc[DAGU_UFS_UTRLDBR / 4] = 1;   // ring slot 0

  // ---- poll for completion ----
  for (Guard = 0; Guard < 2000000; Guard++) {
    if ((Hc[DAGU_UFS_UTRLDBR / 4] & 1U) == 0) {
      break;
    }
    if (Hc[DAGU_UFS_IS / 4] & 0x80000000U) {  // fatal
      break;
    }
  }

  Ocs = W[2] & 0xffU;
  RspUpiu = Ucd + DAGU_UCD_RSP_OFF;
  Rsp = RspUpiu[0];
  Sense = RspUpiu[1];

  DEBUG ((DEBUG_ERROR,
    "UFSX: poll=%u ocs=%x rsp=%02x status=%02x doorbell=%08x is=%08x\n",
    Guard, Ocs, Rsp, Sense, Hc[DAGU_UFS_UTRLDBR / 4], Hc[DAGU_UFS_IS / 4]));
  DEBUG ((DEBUG_ERROR,
    "UFSX: data=%02x %02x %02x %02x %02x %02x %02x %02x\n",
    Data[0], Data[1], Data[2], Data[3], Data[4], Data[5], Data[6], Data[7]));

  FreeAlignedPages (Data, EFI_SIZE_TO_PAGES (4096));
  FreeAlignedPages (Ucd, EFI_SIZE_TO_PAGES (DAGU_UCD_SIZE));
}


//
// Walk the block devices the firmware published and read the first block of each.
// UFSDxe (Qualcomm binary, loaded from DXE.inc) already brought the controller up and
// parsed the GPT, so this proves the storage path without us issuing any UTP command.
//
STATIC
VOID
DaguBlockProbe (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  UINTN                  Count, Index;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  EFI_BLOCK_IO_MEDIA     *Media;
  VOID                   *Buffer;

  Handles = NULL;
  Status  = gBS->LocateHandleBuffer (
                        ByProtocol,
                        &gEfiBlockIoProtocolGuid,
                        NULL,
                        &Count,
                        &Handles
                        );
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    DEBUG ((DEBUG_ERROR, "UFSB: no block devices (%r)\n", Status));
    return;
  }

  DEBUG ((DEBUG_ERROR, "UFSB: %u block device handle(s)\n", (UINT32)Count));

  for (Index = 0; Index < Count; Index++) {
    BlockIo = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)) ||
        (BlockIo == NULL) || (BlockIo->Media == NULL))
    {
      continue;
    }

    Media = BlockIo->Media;
    DEBUG ((
      DEBUG_ERROR,
      "UFSB: dev%u present=%u blksz=%u last=%lx ro=%u\n",
      (UINT32)Index, (UINT32)Media->MediaPresent, Media->BlockSize,
      (UINT64)Media->LastBlock, (UINT32)Media->ReadOnly
      ));

    if (!Media->MediaPresent || (Media->BlockSize == 0)) {
      continue;
    }

    Buffer = AllocatePool (Media->BlockSize);
    if (Buffer == NULL) {
      continue;
    }

    Status = BlockIo->ReadBlocks (BlockIo, Media->MediaId, 0, Media->BlockSize, Buffer);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "UFSB: dev%u read failed %r\n", (UINT32)Index, Status));
    } else {
      UINT8  *Bytes = (UINT8 *)Buffer;
      DEBUG ((
        DEBUG_ERROR,
        "UFSB: dev%u blk0=%02x %02x %02x %02x %02x %02x  mbr_sig=%02x%02x  gpt=%c%c%c%c%c%c%c%c\n",
        (UINT32)Index,
        Bytes[0], Bytes[1], Bytes[2], Bytes[3], Bytes[4], Bytes[5],
        Bytes[510], Bytes[511],
        Bytes[0], Bytes[1], Bytes[2], Bytes[3], Bytes[4], Bytes[5], Bytes[6], Bytes[7]
        ));
    }

    FreePool (Buffer);
  }

  FreePool (Handles);
}


//
// Read the first blocks of the largest non-disk device, which is the userdata
// partition (106.7 GiB). Purpose: prove the partition we care about is reachable
// and see what file system is on it right now. Runs through UFSDxe BlockIo, so no
// UTP command and no SMMU programming is involved.
//
#define DAGU_USERDATA_MIN_BLOCKS  0x1000000ULL   // 64 GiB, rules out everything but userdata

STATIC
VOID
DaguUserdataProbe (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles;
  UINTN                  Count, Index, Found;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  EFI_BLOCK_IO_MEDIA     *Media;
  UINT8                  *Buffer;

  Handles = NULL;
  Found   = 0;
  Status  = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    BlockIo = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)) ||
        (BlockIo == NULL) || (BlockIo->Media == NULL))
    {
      continue;
    }

    Media = BlockIo->Media;
    if (!Media->MediaPresent || (Media->BlockSize == 0) || (Media->LastBlock < DAGU_USERDATA_MIN_BLOCKS)) {
      continue;
    }

    Found++;
    Buffer = AllocatePool (Media->BlockSize * 2);
    if (Buffer == NULL) {
      continue;
    }
    ZeroMem (Buffer, Media->BlockSize * 2);

    Status = BlockIo->ReadBlocks (BlockIo, Media->MediaId, 0, Media->BlockSize * 2, Buffer);
    if (EFI_ERROR (Status)) {
      DEBUG ((DEBUG_ERROR, "UFSD: userdata read failed %r\n", Status));
    } else {
      // f2fs keeps its superblock at offset 1024 with magic 0xF2F52010.
      UINT32  Magic1024;
      UINT32  Magic2048;
      Magic1024 = (UINT32)Buffer[1024] | ((UINT32)Buffer[1025] << 8) |
                  ((UINT32)Buffer[1026] << 16) | ((UINT32)Buffer[1027] << 24);
      Magic2048 = (UINT32)Buffer[2048] | ((UINT32)Buffer[2049] << 8) |
                  ((UINT32)Buffer[2050] << 16) | ((UINT32)Buffer[2051] << 24);
      DEBUG ((
        DEBUG_ERROR,
        "UFSD: userdata last=%lx bytes=%lx  magic1024=%08x magic2048=%08x  hdr=%02x %02x %02x %02x | %02x %02x %02x %02x\n",
        (UINT64)Media->LastBlock,
        (UINT64)(Media->LastBlock + 1) * Media->BlockSize,
        Magic1024,
        Magic2048,
        Buffer[0], Buffer[1], Buffer[2], Buffer[3],
        Buffer[1024], Buffer[1025], Buffer[1026], Buffer[1027]
        ));
    }

    FreePool (Buffer);
  }

  if (Found == 0) {
    DEBUG ((DEBUG_ERROR, "UFSD: no device larger than 64 GiB besides the whole disk\n"));
  }

  FreePool (Handles);
}


//
// Read-only dump of the apps-SMMU state for the UFS streams.
//
// SM8250 declares iommus = <&apps_smmu 0x0e0 0>, <&apps_smmu 0x4e0 0> for ufshc, so
// those two stream IDs are the ones that matter. ShengUfs uses 0x60, which is the SM8550
// value and would program an unrelated master here.
//
// Nothing is written: this only reports what the firmware left behind, which decides
// whether the UTP command needs a one-line address fix or a full page-table setup.
//
#define DAGU_SMMU_BASE          0x15000000U
#define DAGU_SMMU_IDR0          0x20
#define DAGU_SMMU_IDR1          0x24
#define DAGU_SMMU_IDR2          0x28
#define DAGU_SMMU_SMR_BASE      0x800
#define DAGU_SMMU_S2CR_BASE     0xc00
#define DAGU_SMMU_GROUP_MAX     96

#define DAGU_UFS_STREAM_MEM     0x0e0U
#define DAGU_UFS_STREAM_ICE     0x4e0U

//
// Put the UFS host data path into bypass so the controller does not need a page
// table. S2CR sits at 0xc00 + 4i, and TYPE 0b10 means bypass.
//
// UFSDxe builds its own IOMMU domain and this write invalidates its translation, so
// it stays behind DAGU_SMMU_FORCE_BYPASS until a run proves the controller still
// works with the stream open.
//
#define DAGU_SMMU_FORCE_BYPASS 0

STATIC
VOID
DaguSmmuProbe (
  VOID
  )
{
  volatile UINT32  *Smmu;
  UINT32           Idr0, Idr1, Idr2;
  UINT32           Count, Banks, SmrValue, S2CrValue;
  UINT32           Index, StreamId, Matched;
  UINT32           SmrMem, SmrIce, S2CrMem, S2CrIce;
  BOOLEAN          FoundMem, FoundIce;

  Smmu = (volatile UINT32 *)(UINTN)DAGU_SMMU_BASE;

  Idr0 = Smmu[DAGU_SMMU_IDR0 / 4];
  Idr1 = Smmu[DAGU_SMMU_IDR1 / 4];
  Idr2 = Smmu[DAGU_SMMU_IDR2 / 4];

  // Same decoding ShengUfs uses: IDR0 low byte is the SMR count, IDR1 low byte the
  // context bank count.
  Count = Idr0 & 0xFF;
  Banks = Idr1 & 0xFF;

  DEBUG ((
    DEBUG_ERROR,
    "SMMU: idr0=%08x idr1=%08x idr2=%08x smr=%u cb=%u\n",
    Idr0, Idr1, Idr2, Count, Banks
    ));

  if (Count > DAGU_SMMU_GROUP_MAX) {
    Count = DAGU_SMMU_GROUP_MAX;
  }

  SmrMem = 0;  SmrIce = 0;
  S2CrMem = 0; S2CrIce = 0;
  FoundMem = FALSE;
  FoundIce = FALSE;
  Matched  = 0;

  for (Index = 0; Index < Count; Index++) {
    SmrValue = Smmu[(DAGU_SMMU_SMR_BASE + 4 * Index) / 4];
    if ((SmrValue & 0x80000000U) == 0) {
      continue;   // SMR.V: group not valid
    }

    StreamId = SmrValue & 0xFFFF;
    Matched++;

    if ((StreamId == DAGU_UFS_STREAM_MEM) || (StreamId == DAGU_UFS_STREAM_ICE)) {
      // S2CR sits in the context bank window: base + (pages + bank) * 4096, register
      // offset 0x00 within the bank. Read it through the same window the spec names.
      UINT32  S2CrOffset;

      //
      // SMMU-v2 fixes both arrays at constant offsets: SMR[i] at 0x800 + 4i and
      // S2CR[i] at 0xc00 + 4i. Deriving one from the SMR count, or from the page
      // and bank geometry, lands outside both and reads zero.
      //
      S2CrOffset = DAGU_SMMU_S2CR_BASE + 4 * Index;
      S2CrValue  = Smmu[S2CrOffset / 4];

      if (StreamId == DAGU_UFS_STREAM_MEM) {
        SmrMem   = SmrValue;
        S2CrMem  = S2CrValue;
        FoundMem = TRUE;
      } else {
        SmrIce   = SmrValue;
        S2CrIce  = S2CrValue;
        FoundIce = TRUE;
      }
    }
  }

  DEBUG ((
    DEBUG_ERROR,
    "SMMU: valid groups=%u  mem_stream_found=%u ice_stream_found=%u\n",
    Matched, (UINT32)FoundMem, (UINT32)FoundIce
    ));

  // S2CR bit31 type: 0 means translation (fault), 1 means bypass. Bits 27:24 hold the
  // memory attribute, bit6 the fault behaviour.
  DEBUG ((
    DEBUG_ERROR,
    "SMMU: mem smr=%08x s2cr=%08x bypass=%u | ice smr=%08x s2cr=%08x bypass=%u\n",
    SmrMem, S2CrMem, (UINT32)((S2CrMem >> 31) & 1U),
    SmrIce, S2CrIce, (UINT32)((S2CrIce >> 31) & 1U)
    ));

  if (DAGU_SMMU_FORCE_BYPASS) {
    for (Index = 0; Index < Count; Index++) {
      SmrValue = Smmu[(DAGU_SMMU_SMR_BASE + 4 * Index) / 4];
      if ((SmrValue & 0x80000000U) == 0) {
        continue;
      }
      if ((SmrValue & 0xFFFFU) != DAGU_UFS_STREAM_MEM) {
        continue;
      }
      Smmu[(DAGU_SMMU_S2CR_BASE + 4 * Index) / 4] = 0x2;   // TYPE 0b10: bypass
      DEBUG ((DEBUG_ERROR, "SMMU: forced bypass on group %u (smr=%08x)\n", Index, SmrValue));
    }
  }

  // A short scan of the first few groups, useful when neither stream matched: it shows
  // how the firmware laid out the groups.
  for (Index = 0; Index < 8 && Index < Count; Index++) {
    SmrValue = Smmu[(DAGU_SMMU_SMR_BASE + 4 * Index) / 4];
    DEBUG ((DEBUG_ERROR, "SMMU: g%u=%08x\n", Index, SmrValue));
  }
}

//
// Write the head of the Advanced Logger ring to the tail of logfs.
//
// Only the 8 MiB logfs partition is touched, identified by its exact media size,
// and only its last 4 MiB.  Recovery in TWRP or Android:
//
//   dd if=/dev/block/by-name/logfs of=/sdcard/ulog.bin bs=1M skip=4 count=4
//
// The dump is the raw ring, header included, so DecodeUefiLog.py can read it.
//
STATIC
VOID
DaguDumpRawRing (
  VOID
  )
{
  EFI_STATUS             Status;
  EFI_HANDLE             *Handles = NULL;
  UINTN                  Count    = 0;
  UINTN                  Index;
  EFI_BLOCK_IO_PROTOCOL  *BlockIo;
  EFI_BLOCK_IO_MEDIA     *Media;
  UINT64                 Total;
  UINT64                 Blocks;
  UINT64                 Lba;
  UINT8                  *Source;

  if (FixedPcdGet64 (PcdAdvancedLoggerBase) == 0) {
    return;
  }

  if ((UINT64)FixedPcdGet32 (PcdAdvancedLoggerPages) * EFI_PAGE_SIZE < DAGU_RAW_RING_BYTES) {
    return;
  }

  Source = (UINT8 *)(UINTN)FixedPcdGet64 (PcdAdvancedLoggerBase);

  Status = gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &Count, &Handles);
  if (EFI_ERROR (Status) || (Handles == NULL)) {
    return;
  }

  for (Index = 0; Index < Count; Index++) {
    BlockIo = NULL;
    if (EFI_ERROR (gBS->HandleProtocol (Handles[Index], &gEfiBlockIoProtocolGuid, (VOID **)&BlockIo)) ||
        (BlockIo == NULL) || (BlockIo->Media == NULL))
    {
      continue;
    }

    Media = BlockIo->Media;
    if (Media->ReadOnly || (Media->BlockSize == 0) || (Media->LastBlock == 0)) {
      continue;
    }

    //
    // Match logfs by size alone: every other volume here is far larger, and
    // writing a log over a real file system would be unrecoverable.
    //
    Total = MultU64x32 (Media->LastBlock + 1, Media->BlockSize);
    if (Total != DAGU_LOGFS_BYTES) {
      continue;
    }

    Blocks = DAGU_RAW_RING_BYTES / Media->BlockSize;
    if ((Blocks == 0) || ((Media->LastBlock + 1) <= Blocks)) {
      continue;
    }

    Lba    = Media->LastBlock + 1 - Blocks;
    Status = BlockIo->WriteBlocks (BlockIo, Media->MediaId, Lba, Blocks * Media->BlockSize, Source);
    DEBUG ((
      DEBUG_ERROR,
      "DAGULOG: raw ring -> logfs LBA 0x%lx, %u KiB, %r\n",
      Lba,
      (UINT32)(Blocks * Media->BlockSize / 1024),
      Status
      ));
  }

  FreePool (Handles);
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
  // Mirror the ring right away and then every 10 s for the first 100 s: a
  // stall anywhere between DXE dispatch and the menu still leaves a full log.
  //
  if ((mRawDumpTick < 200) && ((mRawDumpTick++ % 20) == 0)) {
    DaguDumpRawRing ();
  }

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
    DaguUfsRead ();
    DaguBlockProbe ();
    DaguUserdataProbe ();
    DaguSmmuProbe ();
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
