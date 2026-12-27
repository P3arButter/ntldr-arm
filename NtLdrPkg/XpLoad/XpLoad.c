/** @file
 * An entry of the Windows boot menu (bootmgfw.efi, Windows RT) that starts \EFI\XP\NTLDR.EFI from an EFI system partition.
 *
 * The boot menu starts Windows boot applications only, such as winload.efi. They run with page tables and exception vectors of the boot manager; what the
 * firmware had is in the parameters. With that back in place the firmware's services work, and an ordinary EFI program can be started.
 **/
#include <Uefi.h>
#include <Library/BaseLib.h>
#include <Library/DevicePathLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/BlockIo.h>

#define LOADER L"\\EFI\\XP\\NTLDR.EFI"

typedef struct {
  UINT32 Signature[2];                                          /* "BOOT APP" */
  UINT32 Version, Size, ImageType, TranslationType;
  UINT64 ImageBase;
  UINT32 ImageSize, MemoryData, Entry, BootDevice, Firmware, ReturnArguments;   /* the last five: offsets from here */
} BOOT_PARAMETERS;

typedef struct {
  UINT32 Version, Reserved;
  EFI_HANDLE Image;
  EFI_SYSTEM_TABLE *SystemTable;
  struct { UINT32 Sctlr, Vbar, Reserved[2], Tpidrprw; } Exceptions;
  struct { UINT32 Extensions, PageDirectory, TtbrFlags, SoftwarePageDirectory, Mapped; } Memory;
  UINT32 Interrupts;
} FIRMWARE_STATE;

STATIC_ASSERT (OFFSET_OF (BOOT_PARAMETERS, Firmware) == 48, "layout of the boot manager");
STATIC_ASSERT (OFFSET_OF (FIRMWARE_STATE, Interrupts) == 56, "layout of the boot manager");

/* everything is in registers before the page tables change */
STATIC VOID FirmwareContext (UINT32 Ttbr, UINT32 Tpidrprw, UINT32 Sctlr, UINT32 Vbar, UINT32 Interrupts)
{
  __asm__ volatile (
    "cpsid i\n dsb\n"
    "mcr p15, 0, %0, c2, c0, 0\n isb\n"
    "mcr p15, 0, %5, c8, c7, 0\n mcr p15, 0, %5, c7, c5, 6\n dsb\n isb\n"      /* TLBIALL, BPIALL */
    "mcr p15, 0, %1, c13, c0, 4\n"
    "mcr p15, 0, %2, c1, c0, 0\n isb\n"
    "mcr p15, 0, %5, c8, c7, 0\n mcr p15, 0, %5, c7, c5, 6\n dsb\n isb\n"
    "mcr p15, 0, %3, c12, c0, 0\n isb\n"
    "cmp %4, #0\n beq 1f\n cpsie i\n 1:\n"
    :: "r" (Ttbr), "r" (Tpidrprw), "r" (Sctlr), "r" (Vbar), "r" (Interrupts), "r" (0) : "cc", "memory");
}

STATIC EFI_STATUS StartLoader (EFI_HANDLE Parent)
{
  EFI_HANDLE *Volumes, Image; UINTN Count; EFI_STATUS S, Last = EFI_NOT_FOUND;
  S = gBS->LocateHandleBuffer (ByProtocol, &gEfiSimpleFileSystemProtocolGuid, NULL, &Count, &Volumes);
  if (EFI_ERROR (S)) return S;
  for (UINTN k = 0; k < 2 * Count; k++) {                       /* built-in disks before sticks and cards */
    EFI_HANDLE V = Volumes[k % Count]; EFI_BLOCK_IO_PROTOCOL *Bio; EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs; EFI_FILE_PROTOCOL *Root, *F;
    BOOLEAN Removable = !EFI_ERROR (gBS->HandleProtocol (V, &gEfiBlockIoProtocolGuid, (VOID **)&Bio)) && Bio->Media->RemovableMedia;
    if (Removable != (k >= Count)) continue;
    if (EFI_ERROR (gBS->HandleProtocol (V, &gEfiSimpleFileSystemProtocolGuid, (VOID **)&Fs)) || EFI_ERROR (Fs->OpenVolume (Fs, &Root))) continue;
    S = Root->Open (Root, &F, LOADER, EFI_FILE_MODE_READ, 0);
    if (!EFI_ERROR (S)) F->Close (F);
    Root->Close (Root);
    if (EFI_ERROR (S)) continue;
    Last = gBS->LoadImage (FALSE, Parent, FileDevicePath (V, LOADER), NULL, 0, &Image);
    if (!EFI_ERROR (Last)) Last = gBS->StartImage (Image, NULL, NULL);
  }
  return Last;
}

INT32 _ModuleEntryPoint (BOOT_PARAMETERS *P, VOID *Library)
{
  FIRMWARE_STATE *F; EFI_STATUS S; CHAR16 Text[] = L"0x00000000\r\n";
  if (P == NULL || P->Firmware == 0) return (INT32)0xC000000D;  /* STATUS_INVALID_PARAMETER */
  F = (FIRMWARE_STATE *)((UINT8 *)P + P->Firmware);
  if (F->SystemTable == NULL) return (INT32)0xC000000D;
  gST = F->SystemTable; gImageHandle = F->Image;
  FirmwareContext (F->Memory.PageDirectory | F->Memory.TtbrFlags, F->Exceptions.Tpidrprw, F->Exceptions.Sctlr, F->Exceptions.Vbar, F->Interrupts);
  gBS = gST->BootServices;
  gBS->SetWatchdogTimer (0, 0, 0, NULL);
  S = StartLoader (gImageHandle);

  /* The boot manager's own state is gone: say what happened and start again */
  for (UINTN i = 0; i < 8; i++) Text[2 + i] = L"0123456789ABCDEF"[(S >> (28 - 4 * i)) & 15];
  gST->ConOut->OutputString (gST->ConOut, L"\r\nWindows XP did not start: " LOADER L" on the EFI system partition, error ");
  gST->ConOut->OutputString (gST->ConOut, Text);
  gBS->Stall (15000000);
  gST->RuntimeServices->ResetSystem (EfiResetCold, S, 0, NULL);
  return 0;
}
