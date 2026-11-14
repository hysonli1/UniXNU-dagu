/** @file DebugLib that writes to the console and to a reserved RAM buffer.

  Adapted from MdePkg BaseDebugLibSerialPort: the message still goes to
  SerialPortWrite (the framebuffer console here) and is additionally appended to
  the buffer at PcdDaguLogBufferBase so DaguLogDxe can persist it.
**/
#include <Base.h>
#include <Library/DebugLib.h>
#include <Library/BaseLib.h>
#include <Library/PrintLib.h>
#include <Library/PcdLib.h>
#include <Library/BaseMemoryLib.h>
#include <Library/SerialPortLib.h>
#include <Library/DebugPrintErrorLevelLib.h>
#include <DaguLogBuffer.h>

#define MAX_DEBUG_MESSAGE_LENGTH  0x100

VA_LIST  mVaListNull;

STATIC
VOID
DaguLogAppend (
  IN CONST CHAR8  *Text,
  IN UINTN         Length
  )
{
  UINT64           Base;
  UINT32           Size;
  DAGU_LOG_HEADER  *Header;
  UINT8            *Area;
  UINT32           Room;

  Base = FixedPcdGet64 (PcdDaguLogBufferBase);
  Size = FixedPcdGet32 (PcdDaguLogBufferSize);
  if ((Base == 0) || (Size <= sizeof (DAGU_LOG_HEADER))) {
    return;
  }

  Header = (DAGU_LOG_HEADER *)(UINTN)Base;
  if (Header->Magic != DAGU_LOG_MAGIC) {
    Header->Magic    = DAGU_LOG_MAGIC;
    Header->Size     = Size - sizeof (DAGU_LOG_HEADER);
    Header->Used     = 0;
    Header->Reserved = 0;
  }

  Area = (UINT8 *)(Header + 1);
  if (Header->Used >= Header->Size) {
    return;
  }

  Room = Header->Size - Header->Used;
  if (Length > Room) {
    Length = Room;
  }

  CopyMem (Area + Header->Used, Text, Length);
  Header->Used += (UINT32)Length;
}

RETURN_STATUS
EFIAPI
DaguDebugLibConstructor (
  VOID
  )
{
  return SerialPortInitialize ();
}

VOID
DebugPrintMarker (
  IN UINTN        ErrorLevel,
  IN CONST CHAR8  *Format,
  IN VA_LIST      VaListMarker,
  IN BASE_LIST    BaseListMarker
  )
{
  CHAR8  Buffer[MAX_DEBUG_MESSAGE_LENGTH];
  UINTN  Length;

  ASSERT (Format != NULL);

  //
  // Deliberately ignore the error-level mask: during bring-up every message the
  // firmware emits must reach both the console and the log buffer, including in
  // RELEASE builds where the DEBUG macro would otherwise be compiled out.
  //
  (VOID)ErrorLevel;

  if (BaseListMarker == NULL) {
    AsciiVSPrint (Buffer, sizeof (Buffer), Format, VaListMarker);
  } else {
    AsciiBSPrint (Buffer, sizeof (Buffer), Format, BaseListMarker);
  }

  Length = AsciiStrLen (Buffer);
  SerialPortWrite ((UINT8 *)Buffer, Length);
  DaguLogAppend (Buffer, Length);
}

VOID
EFIAPI
DebugPrint (
  IN UINTN        ErrorLevel,
  IN CONST CHAR8  *Format,
  ...
  )
{
  VA_LIST  Marker;

  VA_START (Marker, Format);
  DebugVPrint (ErrorLevel, Format, Marker);
  VA_END (Marker);
}

VOID
EFIAPI
DebugVPrint (
  IN UINTN        ErrorLevel,
  IN CONST CHAR8  *Format,
  IN VA_LIST      VaListMarker
  )
{
  DebugPrintMarker (ErrorLevel, Format, VaListMarker, NULL);
}

VOID
EFIAPI
DebugBPrint (
  IN UINTN        ErrorLevel,
  IN CONST CHAR8  *Format,
  IN BASE_LIST    BaseListMarker
  )
{
  DebugPrintMarker (ErrorLevel, Format, mVaListNull, BaseListMarker);
}

VOID
EFIAPI
DebugAssert (
  IN CONST CHAR8  *FileName,
  IN UINTN        LineNumber,
  IN CONST CHAR8  *Description
  )
{
  CHAR8  Buffer[MAX_DEBUG_MESSAGE_LENGTH];
  UINTN  Length;

  AsciiSPrint (Buffer, sizeof (Buffer), "ASSERT [%a] %a(%d): %a\n", gEfiCallerBaseName, FileName, LineNumber, Description);
  Length = AsciiStrLen (Buffer);
  SerialPortWrite ((UINT8 *)Buffer, Length);
  DaguLogAppend (Buffer, Length);

  if ((PcdGet8 (PcdDebugPropertyMask) & DEBUG_PROPERTY_ASSERT_BREAKPOINT_ENABLED) != 0) {
    CpuBreakpoint ();
  } else if ((PcdGet8 (PcdDebugPropertyMask) & DEBUG_PROPERTY_ASSERT_DEADLOOP_ENABLED) != 0) {
    CpuDeadLoop ();
  }
}

VOID *
EFIAPI
DebugClearMemory (
  OUT VOID  *Buffer,
  IN UINTN  Length
  )
{
  ASSERT (Buffer != NULL);
  return SetMem (Buffer, Length, PcdGet8 (PcdDebugClearMemoryValue));
}

BOOLEAN
EFIAPI
DebugAssertEnabled (
  VOID
  )
{
  return (BOOLEAN)((PcdGet8 (PcdDebugPropertyMask) & DEBUG_PROPERTY_DEBUG_ASSERT_ENABLED) != 0);
}

BOOLEAN
EFIAPI
DebugPrintEnabled (
  VOID
  )
{
  return (BOOLEAN)((PcdGet8 (PcdDebugPropertyMask) & DEBUG_PROPERTY_DEBUG_PRINT_ENABLED) != 0);
}

BOOLEAN
EFIAPI
DebugCodeEnabled (
  VOID
  )
{
  return (BOOLEAN)((PcdGet8 (PcdDebugPropertyMask) & DEBUG_PROPERTY_DEBUG_CODE_ENABLED) != 0);
}

BOOLEAN
EFIAPI
DebugClearMemoryEnabled (
  VOID
  )
{
  return (BOOLEAN)((PcdGet8 (PcdDebugPropertyMask) & DEBUG_PROPERTY_CLEAR_MEMORY_ENABLED) != 0);
}

BOOLEAN
EFIAPI
DebugPrintLevelEnabled (
  IN CONST UINTN  ErrorLevel
  )
{
  return (BOOLEAN)((ErrorLevel & PcdGet32 (PcdFixedDebugPrintErrorLevel)) != 0);
}
