/*
 * \LIVE.IMG on the boot volume: the whole system disk, compressed. It is read into memory and the system runs from there; the medium can go.
 *
 * The file (all numbers little endian): "XPLIVE1\0", chunk size as a power of two, number of chunks, 64-bit number of sectors, then the
 * offsets of the chunks in the file and its end. A chunk of no bytes is zeros, one of full size is stored as it is, any other is a zstd frame.
 *
 * Here the disk is a block device of the firmware, which finds the partitions and file systems on it; virtdisk.sys has the same
 * reader for the system (livedisk.c there) and keeps what is written in memory of its own.
 */
#include <Uefi.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseMemoryLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/GraphicsOutput.h>
#include <Guid/FileInfo.h>
#include "Live.h"

STATIC VOID *PoolAlloc (UINTN Size) { VOID *P; return EFI_ERROR (gBS->AllocatePool (EfiBootServicesData, Size, &P)) ? NULL : P; }
typedef struct ZSTD_DCtx_s ZSTD_DCtx;                          /* Zstd.c */
ZSTD_DCtx *ZSTD_createDCtx (VOID);
UINTN ZSTD_decompressDCtx (ZSTD_DCtx *Ctx, VOID *Out, UINTN OutSize, CONST VOID *In, UINTN InSize);

typedef struct { CHAR8 Magic[8]; UINT32 ChunkShift, Chunks; UINT64 Sectors; UINT32 Offset[1]; } LIVE_HEAD;
#define CACHED 32
EFI_HANDLE gLiveDisk;
STATIC LIVE_RAM *gRam;
STATIC LIVE_HEAD *gHead;                                       /* a copy in one piece */
STATIC ZSTD_DCtx *gCtx;
STATIC UINT8 *gPacked, *gCache; STATIC UINT32 gChunk[CACHED], gUsed[CACHED], gClock;

STATIC BOOLEAN FileRead (UINT64 Off, UINT8 *Buf, UINTN Bytes)
{
  for (UINT32 i = 0; i < gRam->Pieces && Bytes; i++) {
    UINT64 Size = (UINT64)gRam->Piece[i].Sectors * 512; UINTN n;
    if (Off >= Size) { Off -= Size; continue; }
    n = Bytes > Size - Off ? (UINTN)(Size - Off) : Bytes;
    CopyMem (Buf, (UINT8 *)(UINTN)gRam->Piece[i].Base + (UINTN)Off, n);
    Buf += n; Bytes -= n; Off = 0;
  }
  return Bytes == 0;
}

STATIC UINT8 *Chunk (UINT32 c)
{
  UINT32 Size = 1u << gHead->ChunkShift, Len, Old = 0; UINT8 *D;
  for (UINT32 i = 0; i < CACHED; i++) {
    if (gChunk[i] == c) { gUsed[i] = ++gClock; return gCache + ((UINTN)i << gHead->ChunkShift); }
    if (gUsed[i] < gUsed[Old]) Old = i;
  }
  D = gCache + ((UINTN)Old << gHead->ChunkShift); gChunk[Old] = ~0u;
  Len = gHead->Offset[c + 1] - gHead->Offset[c];
  if (Len > Size) return NULL;
  if (Len == 0) SetMem (D, Size, 0);
  else if (!FileRead (gHead->Offset[c], Len == Size ? D : gPacked, Len)) return NULL;
  else if (Len != Size && ZSTD_decompressDCtx (gCtx, D, Size, gPacked, Len) != Size) return NULL;
  gChunk[Old] = c; gUsed[Old] = ++gClock;
  return D;
}

STATIC EFI_STATUS EFIAPI LiveReset (EFI_BLOCK_IO_PROTOCOL *This, BOOLEAN Verify) { return EFI_SUCCESS; }
STATIC EFI_STATUS EFIAPI LiveFlush (EFI_BLOCK_IO_PROTOCOL *This) { return EFI_SUCCESS; }
STATIC EFI_STATUS EFIAPI LiveWrite (EFI_BLOCK_IO_PROTOCOL *This, UINT32 Id, EFI_LBA Lba, UINTN Bytes, VOID *Buf) { return EFI_WRITE_PROTECTED; }
STATIC EFI_STATUS EFIAPI LiveRead (EFI_BLOCK_IO_PROTOCOL *This, UINT32 Id, EFI_LBA Lba, UINTN Bytes, VOID *Buf)
{
  UINT32 Size = 1u << gHead->ChunkShift; UINT64 Off = Lba * 512; UINT8 *Out = Buf;
  if (Bytes & 511) return EFI_BAD_BUFFER_SIZE;
  if (Lba + Bytes / 512 > gHead->Sectors) return EFI_INVALID_PARAMETER;
  while (Bytes) {
    UINT32 In = (UINT32)Off & (Size - 1); UINTN n = Size - In; UINT8 *D = Chunk ((UINT32)(Off >> gHead->ChunkShift));
    if (D == NULL) return EFI_DEVICE_ERROR;
    if (n > Bytes) n = Bytes;
    CopyMem (Out, D + In, n); Out += n; Off += n; Bytes -= n;
  }
  return EFI_SUCCESS;
}

#pragma pack(1)
STATIC struct { VENDOR_DEVICE_PATH Vendor; EFI_DEVICE_PATH_PROTOCOL End; } gPath = {
  { { HARDWARE_DEVICE_PATH, HW_VENDOR_DP, { sizeof (VENDOR_DEVICE_PATH), 0 } }, { 0x5b1f7c0e, 0x43d2, 0x4d0a, { 0x9e, 0x31, 0x58, 0x50, 0x4c, 0x49, 0x56, 0x45 } } },
  { END_DEVICE_PATH_TYPE, END_ENTIRE_DEVICE_PATH_SUBTYPE, { sizeof (EFI_DEVICE_PATH_PROTOCOL), 0 } } };
#pragma pack()
STATIC EFI_BLOCK_IO_MEDIA gMedia;
STATIC EFI_BLOCK_IO_PROTOCOL gBio = { EFI_BLOCK_IO_PROTOCOL_REVISION, &gMedia, LiveReset, LiveRead, LiveWrite, LiveFlush };

BOOLEAN IsLiveHandle (EFI_HANDLE H)
{
  EFI_DEVICE_PATH_PROTOCOL *P;
  return !EFI_ERROR (gBS->HandleProtocol (H, &gEfiDevicePathProtocolGuid, (VOID **)&P)) && CompareMem (P, &gPath.Vendor, sizeof gPath.Vendor) == 0;
}

/* the bar NTLDR shows while it reads its files */
STATIC VOID Bar (UINT32 Done, UINT32 All)
{
  EFI_GRAPHICS_OUTPUT_PROTOCOL *G; EFI_GRAPHICS_OUTPUT_BLT_PIXEL White = { 255, 255, 255, 0 }, Grey = { 64, 64, 64, 0 };
  if (EFI_ERROR (gBS->LocateProtocol (&gEfiGraphicsOutputProtocolGuid, NULL, (VOID **)&G))) return;
  UINTN W = G->Mode->Info->HorizontalResolution, Y = G->Mode->Info->VerticalResolution * 15 / 16, X = W / 4, L = (UINTN)((UINT64)(W / 2) * Done / All);
  if (L) G->Blt (G, &White, EfiBltVideoFill, 0, 0, X, Y, L, 8, 0);
  if (L < W / 2) G->Blt (G, &Grey, EfiBltVideoFill, 0, 0, X + L, Y, W / 2 - L, 8, 0);
}

BOOLEAN LiveLoad (EFI_FILE_PROTOCOL *Root, LIVE_RAM *Ram)
{
  EFI_FILE_PROTOCOL *F; UINT8 Info[256]; UINTN n = sizeof Info; UINT32 Pages, Left, Try, All, Done = 0; LIVE_HEAD H; EFI_STATUS S;
  if (EFI_ERROR (Root->Open (Root, &F, L"\\LIVE.IMG", EFI_FILE_MODE_READ, 0))) return FALSE;
  if (EFI_ERROR (F->GetInfo (F, &gEfiFileInfoGuid, &n, Info))) goto Bad;
  UINT64 Size = ((EFI_FILE_INFO *)Info)->FileSize;
  if (Size < sizeof H || Size > 0xC0000000u) goto Bad;
  Print (L"live system: %u MB\n", (UINT32)(Size >> 20));
  SetMem (Ram, sizeof *Ram, 0); gRam = Ram; All = Pages = Left = (UINT32)((Size + 4095) >> 12);
  for (Try = Left; Left; ) {                                   /* above what the loader itself needs, if there is anything; in as few pieces as it takes */
    EFI_PHYSICAL_ADDRESS A = 0xFFFFFFFFu;
    if (Try > Left) Try = Left;
    if (EFI_ERROR (gBS->AllocatePages (AllocateMaxAddress, EfiReservedMemoryType, Try, &A))) { Try /= 2; if (Try < 256) { Print (L"  not enough memory\n"); goto Bad; } continue; }
    if (Ram->Pieces == LIVE_PIECES) { Print (L"  memory in too many pieces\n"); goto Bad; }
    Ram->Piece[Ram->Pieces].Base = (UINT32)A; Ram->Piece[Ram->Pieces++].Sectors = Try * 8; Left -= Try;
    for (UINT32 p = 0; p < Try; p += 1024) {
      UINTN Want = (UINTN)(Try - p > 1024 ? 1024 : Try - p) << 12;
      S = F->Read (F, &Want, (UINT8 *)(UINTN)A + ((UINTN)p << 12));
      if (EFI_ERROR (S)) { Print (L"  read error: %r\n", S); goto Bad; }
      Done += (UINT32)(Want >> 12); Bar (Done < All ? Done : All, All);
    }
  }
  Ram->Sectors = Pages * 8;
  if (!FileRead (0, (UINT8 *)&H, sizeof H) || CompareMem (H.Magic, "XPLIVE1", 8) != 0 || H.ChunkShift < 12 || H.ChunkShift > 20 ||
      H.Chunks != ((H.Sectors * 512 + (1u << H.ChunkShift) - 1) >> H.ChunkShift)) { Print (L"  LIVE.IMG is not a live system\n"); goto Bad; }
  n = OFFSET_OF (LIVE_HEAD, Offset) + ((UINTN)H.Chunks + 1) * 4;
  gHead = PoolAlloc (n); gPacked = PoolAlloc (1u << H.ChunkShift); gCache = PoolAlloc ((UINTN)CACHED << H.ChunkShift); gCtx = ZSTD_createDCtx ();
  if (!gHead || !gPacked || !gCache || !gCtx || !FileRead (0, (UINT8 *)gHead, n) || gHead->Offset[H.Chunks] > Size) goto Bad;
  SetMem (gChunk, sizeof gChunk, 0xFF);
  gMedia.MediaPresent = TRUE; gMedia.ReadOnly = TRUE; gMedia.BlockSize = 512; gMedia.LastBlock = H.Sectors - 1;
  S = gBS->InstallMultipleProtocolInterfaces (&gLiveDisk, &gEfiDevicePathProtocolGuid, &gPath, &gEfiBlockIoProtocolGuid, &gBio, NULL);
  if (EFI_ERROR (S)) { gLiveDisk = NULL; goto Bad; }
  gBS->ConnectController (gLiveDisk, NULL, NULL, TRUE);
  Print (L"  %u sectors, %u pieces, the first at 0x%08x\n", (UINT32)H.Sectors, Ram->Pieces, Ram->Piece[0].Base);
  F->Close (F);
  return TRUE;
Bad:
  F->Close (F); Print (L"  cannot start the live system\n");
  for (UINT32 i = 0; i < Ram->Pieces; i++) gBS->FreePages (Ram->Piece[i].Base, Ram->Piece[i].Sectors / 8);
  Ram->Pieces = 0;
  return FALSE;
}
