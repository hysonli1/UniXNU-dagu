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
#include <Library/PrintLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <DaguLogBuffer.h>

#define DAGU_LOG_FILE_NAME  L"DAGU.LOG"
#define DAGU_LOG_PERIOD     (500 * 1000) /* 100 ns units, 500 ms: flush often before an assert halts dispatch */

STATIC EFI_EVENT  mTimerEvent = NULL;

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

STATIC
VOID
EFIAPI
DaguLogTimer (
  IN EFI_EVENT  Event,
  IN VOID       *Context
  )
{
  FlushLog ();
}

EFI_STATUS
EFIAPI
DaguLogDxeEntry (
  IN EFI_HANDLE        ImageHandle,
  IN EFI_SYSTEM_TABLE  *SystemTable
  )
{
  EFI_STATUS  Status;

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
