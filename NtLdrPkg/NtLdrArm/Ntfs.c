/*
 * NTFS for the loader, read only: UEFI firmware knows FAT and nothing else. Every partition with an NTFS boot sector gets the firmware's file
 * system protocol, so the rest of the loader sees no difference. What Windows does later with its log file does not matter here: the files a
 * start needs were written long before. Encrypted files cannot be read; compressed ones can.
 */
#include <Uefi.h>
#include <Library/UefiLib.h>
#include <Library/UefiBootServicesTableLib.h>
#include <Library/BaseMemoryLib.h>
#include <Protocol/SimpleFileSystem.h>
#include <Protocol/BlockIo.h>
#include <Guid/FileInfo.h>
#include "Ntfs.h"

#define ATTR_LIST   0x20
#define ATTR_DATA   0x80
#define ATTR_ROOT   0x90                                       /* $INDEX_ROOT */
#define ATTR_ALLOC  0xA0                                       /* $INDEX_ALLOCATION */
#define FILE_MFT    0
#define FILE_ROOT   5
#define FILE_UPCASE 10
#define NONE        (~0ull)
#define BOUNCE      0x10000u

typedef struct { UINT64 Vcn, Lcn, Count; } RUN;                /* Lcn NONE: a hole, zeros */
typedef struct { UINT8 *Resident; RUN *Runs; UINT32 RunCount, RunMax, UnitShift; UINT64 Size, Valid; } STREAM;      /* UnitShift: clusters of a compression unit, 0: not compressed */
typedef struct {
  EFI_SIMPLE_FILE_SYSTEM_PROTOCOL Fs; EFI_BLOCK_IO_PROTOCOL *Bio; UINT8 *Bounce;
  UINT32 ClusterShift, RecordSize; UINT64 Clusters; STREAM Mft; CHAR16 *Upcase;
} VOLUME;
typedef struct { EFI_FILE_PROTOCOL File; VOLUME *V; STREAM Data; UINT64 Position; UINT64 Reference; BOOLEAN Directory; CHAR16 Name[256]; UINT8 *Unit, *Packed; UINT64 UnitAt; } NTFS_FILE;

STATIC UINT16 Get16 (CONST VOID *P) { CONST UINT8 *b = P; return (UINT16)(b[0] | b[1] << 8); }
STATIC UINT32 Get32 (CONST VOID *P) { CONST UINT8 *b = P; return Get16 (b) | (UINT32)Get16 (b + 2) << 16; }
STATIC UINT64 Get64 (CONST VOID *P) { CONST UINT8 *b = P; return Get32 (b) | LShiftU64 (Get32 (b + 4), 32); }
#define REFERENCE(P) (Get64 (P) & 0xFFFFFFFFFFFFull)           /* without the sequence number */
STATIC VOID *Alloc (UINTN Size) { VOID *P; if (EFI_ERROR (gBS->AllocatePool (EfiBootServicesData, Size, &P))) return NULL; SetMem (P, Size, 0); return P; }
STATIC VOID Release (VOID *P) { if (P) gBS->FreePool (P); }

/* ---- the partition, by bytes ---- */
STATIC EFI_STATUS ReadDisk (VOLUME *V, UINT64 At, UINT8 *Buf, UINT64 Bytes)
{
  UINT32 Block = V->Bio->Media->BlockSize; EFI_STATUS S;
  while (Bytes) {
    UINT32 In = (UINT32)At & (Block - 1); UINTN n;
    if (In == 0 && Bytes >= Block && ((UINTN)Buf & (MAX (V->Bio->Media->IoAlign, 4) - 1)) == 0) {
      n = Bytes > 0x100000 ? 0x100000 : (UINTN)Bytes & ~(UINTN)(Block - 1);
      S = V->Bio->ReadBlocks (V->Bio, V->Bio->Media->MediaId, DivU64x32 (At, Block), n, Buf);
    } else {
      n = BOUNCE - In; if (n > Bytes) n = (UINTN)Bytes;
      S = V->Bio->ReadBlocks (V->Bio, V->Bio->Media->MediaId, DivU64x32 (At, Block), (In + n + Block - 1) & ~(UINTN)(Block - 1), V->Bounce);
      if (!EFI_ERROR (S)) CopyMem (Buf, V->Bounce + In, n);
    }
    if (EFI_ERROR (S)) return S;
    At += n; Buf += n; Bytes -= n;
  }
  return EFI_SUCCESS;
}

/* ---- streams ---- */
STATIC EFI_STATUS ReadClusters (VOLUME *V, STREAM *T, UINT64 At, UINT8 *Buf, UINT64 Bytes)      /* what is allocated, as it is on the disk */
{
  UINT32 r = 0, Shift = V->ClusterShift;
  while (Bytes) {
    UINT64 Vcn = RShiftU64 (At, Shift), n; UINT32 In = (UINT32)At & ((1u << Shift) - 1); EFI_STATUS S;
    while (r < T->RunCount && Vcn >= T->Runs[r].Vcn + T->Runs[r].Count) r++;
    if (r == T->RunCount || Vcn < T->Runs[r].Vcn) return EFI_VOLUME_CORRUPTED;
    n = LShiftU64 (T->Runs[r].Vcn + T->Runs[r].Count - Vcn, Shift) - In; if (n > Bytes) n = Bytes;
    if (T->Runs[r].Lcn == NONE) SetMem (Buf, (UINTN)n, 0);
    else { S = ReadDisk (V, LShiftU64 (T->Runs[r].Lcn + Vcn - T->Runs[r].Vcn, Shift) + In, Buf, n); if (EFI_ERROR (S)) return S; }
    At += n; Buf += (UINTN)n; Bytes -= n;
  }
  return EFI_SUCCESS;
}

STATIC BOOLEAN AddRuns (VOLUME *V, STREAM *T, CONST UINT8 *P, CONST UINT8 *End, UINT64 Vcn)
{
  INT64 Lcn = 0;
  while (P < End && *P) {
    UINT32 a = *P & 15, b = *P >> 4, i; UINT64 Count = 0; INT64 Move = 0;
    if (a == 0 || a > 8 || b > 8 || P + 1 + a + b > End) return FALSE;
    for (i = 0; i < a; i++) Count |= LShiftU64 (P[1 + i], i * 8);
    for (i = 0; i < b; i++) Move |= (INT64)LShiftU64 (P[1 + a + i], i * 8);
    if (b && b < 8 && (P[a + b] & 0x80)) Move |= (INT64)LShiftU64 (~0ull, b * 8);
    Lcn += Move; P += 1 + a + b;
    if (Count == 0 || Count > V->Clusters || (b && (Lcn < 0 || (UINT64)Lcn + Count > V->Clusters))) return FALSE;
    if (T->RunCount == T->RunMax) {
      RUN *New = Alloc ((T->RunMax * 2 + 16) * sizeof (RUN)); if (New == NULL) return FALSE;
      if (T->Runs) CopyMem (New, T->Runs, T->RunCount * sizeof (RUN));
      Release (T->Runs); T->Runs = New; T->RunMax = T->RunMax * 2 + 16;
    }
    T->Runs[T->RunCount].Vcn = Vcn; T->Runs[T->RunCount].Lcn = b ? (UINT64)Lcn : NONE; T->Runs[T->RunCount++].Count = Count; Vcn += Count;
  }
  return TRUE;
}

/* the last two bytes of each 512 are kept elsewhere: a record that was written only in part gives itself away */
STATIC BOOLEAN Fixup (UINT8 *R, UINT32 Size, CONST CHAR8 *Magic)
{
  UINT32 Off = Get16 (R + 4), n = Get16 (R + 6), i;
  if (CompareMem (R, Magic, 4) != 0 || n != (Size >> 9) + 1 || Off + n * 2 > Size) return FALSE;
  for (i = 1; i < n; i++) { UINT8 *E = R + i * 512 - 2; if (Get16 (E) != Get16 (R + Off)) return FALSE; CopyMem (E, R + Off + i * 2, 2); }
  return TRUE;
}

STATIC EFI_STATUS ReadRecord (VOLUME *V, UINT64 Number, UINT8 *R)
{
  EFI_STATUS S = ReadClusters (V, &V->Mft, MultU64x32 (Number, V->RecordSize), R, V->RecordSize);
  if (EFI_ERROR (S)) return S;
  return Fixup (R, V->RecordSize, "FILE") && (Get16 (R + 0x16) & 1) ? EFI_SUCCESS : EFI_VOLUME_CORRUPTED;
}

STATIC BOOLEAN IsNamed (CONST UINT8 *Name, UINT32 Length, CONST CHAR16 *Want)      /* Length in characters */
{
  UINT32 i;
  for (i = 0; i < Length; i++) if (Want[i] == 0 || Get16 (Name + i * 2) != Want[i]) return FALSE;
  return Want[i] == 0;
}

/* Adds what the record has of an attribute to a stream. Vcn: the piece that starts there, NONE: any. */
STATIC EFI_STATUS AddAttribute (VOLUME *V, UINT8 *R, UINT32 Type, CONST CHAR16 *Name, UINT64 Vcn, STREAM *T)
{
  UINT8 *A, *End = R + V->RecordSize; UINT32 Length, Off, n; EFI_STATUS Found = EFI_NOT_FOUND;
  for (A = R + Get16 (R + 0x14); A + 24 <= End && Get32 (A) != 0xFFFFFFFF; A += Length) {
    Length = Get32 (A + 4);
    if (Length < 24 || Length > (UINTN)(End - A)) return EFI_VOLUME_CORRUPTED;
    if (Get32 (A) != Type || Get16 (A + 10) + A[9] * 2u > Length || !IsNamed (A + Get16 (A + 10), A[9], Name)) continue;
    if (A[8] == 0) {                                           /* resident: a copy, as the record goes */
      n = Get32 (A + 16); Off = Get16 (A + 20);
      if (Off > Length || n > Length - Off) return EFI_VOLUME_CORRUPTED;
      T->Resident = Alloc (n + 1); if (T->Resident == NULL) return EFI_OUT_OF_RESOURCES;
      CopyMem (T->Resident, A + Off, n); T->Size = T->Valid = n;
      return EFI_SUCCESS;
    }
    if (Length < 64 || (Vcn != NONE && Get64 (A + 16) != Vcn)) continue;
    if (Get64 (A + 16) == 0) {                                 /* sizes are in the first piece only */
      if (Get16 (A + 12) & 0x4000) return EFI_UNSUPPORTED;     /* encrypted */
      T->Size = Get64 (A + 48); T->Valid = Get64 (A + 56); T->UnitShift = (Get16 (A + 12) & 0xFF) == 1 ? Get16 (A + 34) : 0;
    }
    if (Get16 (A + 32) > Length || !AddRuns (V, T, A + Get16 (A + 32), A + Length, Get64 (A + 16))) return EFI_VOLUME_CORRUPTED;
    Found = EFI_SUCCESS;
  }
  return Found;
}

STATIC EFI_STATUS ReadStream (VOLUME *V, STREAM *T, UINT64 At, UINT8 *Buf, UINT64 Bytes)
{
  UINT64 n;
  if (At > T->Size || Bytes > T->Size - At) return EFI_END_OF_FILE;
  if (T->Resident) { CopyMem (Buf, T->Resident + (UINTN)At, (UINTN)Bytes); return EFI_SUCCESS; }
  n = At >= T->Valid ? 0 : MIN (Bytes, T->Valid - At);         /* past what was written the disk may hold anything */
  if (n < Bytes) SetMem (Buf + (UINTN)n, (UINTN)(Bytes - n), 0);
  return n ? ReadClusters (V, T, At, Buf, n) : EFI_SUCCESS;
}

STATIC VOID CloseStream (STREAM *T) { Release (T->Resident); Release (T->Runs); SetMem (T, sizeof *T, 0); }

STATIC EFI_STATUS OpenStream (VOLUME *V, UINT64 Reference, UINT32 Type, CONST CHAR16 *Name, STREAM *T, BOOLEAN *Directory)
{
  UINT8 *R = Alloc (V->RecordSize), *Part = NULL, *E; STREAM List; EFI_STATUS S; UINT32 Length; UINT64 At;
  SetMem (T, sizeof *T, 0); SetMem (&List, sizeof List, 0);
  if (R == NULL) return EFI_OUT_OF_RESOURCES;
  S = ReadRecord (V, Reference, R);
  if (EFI_ERROR (S)) goto Out;
  if (Directory) *Directory = (Get16 (R + 0x16) & 2) != 0;
  S = AddAttribute (V, R, ATTR_LIST, L"", NONE, &List);
  if (S == EFI_NOT_FOUND) { S = AddAttribute (V, R, Type, Name, NONE, T); goto Out; }
  if (EFI_ERROR (S)) goto Out;
  /* too much for one record: the list says in which others the pieces are, in the order of the data */
  S = EFI_NOT_FOUND;
  if (List.Size > 0x40000 || (Part = Alloc (V->RecordSize)) == NULL) { S = EFI_OUT_OF_RESOURCES; goto Out; }
  if (!List.Resident) {
    if ((E = Alloc ((UINTN)List.Size + 1)) == NULL) { S = EFI_OUT_OF_RESOURCES; goto Out; }
    S = ReadStream (V, &List, 0, E, List.Size); if (EFI_ERROR (S)) { Release (E); goto Out; }
    List.Resident = E; S = EFI_NOT_FOUND;
  }
  for (At = 0; At + 26 <= List.Size; At += Length) {
    E = List.Resident + (UINTN)At; Length = Get16 (E + 4);
    if (Length < 26 || At + Length > List.Size) { S = EFI_VOLUME_CORRUPTED; break; }
    if (Get32 (E) != Type || E[7] + E[6] * 2u > Length || !IsNamed (E + E[7], E[6], Name)) continue;
    if (REFERENCE (E + 16) != Reference) { S = ReadRecord (V, REFERENCE (E + 16), Part); if (EFI_ERROR (S)) break; }
    S = AddAttribute (V, REFERENCE (E + 16) == Reference ? R : Part, Type, Name, Get64 (E + 8), T);
    if (EFI_ERROR (S) || T->Resident) break;
  }
Out:
  if (EFI_ERROR (S)) CloseStream (T);
  CloseStream (&List); Release (Part); Release (R);
  return S;
}

/* ---- compressed files: units of 16 clusters, each LZNT1 of 4 KB pieces ---- */
STATIC BOOLEAN Expand (CONST UINT8 *P, CONST UINT8 *End, UINT8 *Out, UINTN Size)
{
  UINTN o = 0;
  while (P + 2 <= End && Get16 (P) != 0 && o < Size) {
    UINT32 Head = Get16 (P), n = (Head & 0xFFF) + 1; CONST UINT8 *Stop = (P += 2) + n; UINTN Start = o;
    if (Stop > End) return FALSE;
    if (!(Head & 0x8000)) { if (n > Size - o) return FALSE; CopyMem (Out + o, P, n); o += n; P = Stop; }
    else while (P < Stop) {
      UINT32 Flags = *P++;
      for (UINT32 i = 0; i < 8 && P < Stop; i++, Flags >>= 1) {
        UINT32 Shift = 12, Pair, Back, Count;
        if (!(Flags & 1)) { if (o >= Size) return FALSE; Out[o++] = *P++; continue; }
        if (P + 2 > Stop || o == Start) return FALSE;
        for (UINTN d = o - Start - 1; d >= 0x10; d >>= 1) Shift--;      /* the further into the piece, the more bits for the distance */
        Pair = Get16 (P); P += 2; Back = (Pair >> Shift) + 1; Count = (Pair & ((1u << Shift) - 1)) + 3;
        if (Back > o - Start || Count > Size - o) return FALSE;
        for (; Count; Count--, o++) Out[o] = Out[o - Back];
      }
    }
    if (o < Start + 4096 && o < Size) { UINTN Fill = MIN (Start + 4096, Size) - o; SetMem (Out + o, Fill, 0); o += Fill; }
  }
  if (o < Size) SetMem (Out + o, Size - o, 0);
  return TRUE;
}

STATIC EFI_STATUS ReadCompressed (NTFS_FILE *F, UINT64 At, UINT8 *Buf, UINT64 Bytes)
{
  VOLUME *V = F->V; STREAM *T = &F->Data; UINT32 Shift = V->ClusterShift + T->UnitShift, Size = 1u << Shift, r; EFI_STATUS S;
  if (Shift > 24) return EFI_UNSUPPORTED;
  if (F->Unit == NULL) { F->Unit = Alloc (Size); F->Packed = Alloc (Size); F->UnitAt = NONE; if (!F->Unit || !F->Packed) return EFI_OUT_OF_RESOURCES; }
  while (Bytes) {
    UINT64 Unit = RShiftU64 (At, Shift), First = LShiftU64 (Unit, T->UnitShift), Next = First, Last = First + (1u << T->UnitShift); UINT32 In = (UINT32)At & (Size - 1); UINTN n = Size - In;
    if (Unit != F->UnitAt) {
      F->UnitAt = NONE;                                        /* clusters of it that are really there: all: as it is, none: zeros, some: packed */
      for (r = 0; r < T->RunCount && Next < Last; r++)
        if (Next >= T->Runs[r].Vcn && Next < T->Runs[r].Vcn + T->Runs[r].Count) { if (T->Runs[r].Lcn == NONE) break; Next = T->Runs[r].Vcn + T->Runs[r].Count; }
      if (Next > Last) Next = Last;
      if (Next == First) SetMem (F->Unit, Size, 0);
      else {
        UINT32 Got = (UINT32)(Next - First) << V->ClusterShift;
        S = ReadClusters (V, T, LShiftU64 (Unit, Shift), Next == Last ? F->Unit : F->Packed, Got); if (EFI_ERROR (S)) return S;
        if (Next != Last && !Expand (F->Packed, F->Packed + Got, F->Unit, Size)) return EFI_VOLUME_CORRUPTED;
      }
      F->UnitAt = Unit;
    }
    if (n > Bytes) n = (UINTN)Bytes;
    CopyMem (Buf, F->Unit + In, n); At += n; Buf += n; Bytes -= n;
  }
  return EFI_SUCCESS;
}

/* ---- directories: a B tree in the order of the capital letters ---- */
STATIC CHAR16 Upper (VOLUME *V, CHAR16 c) { return V->Upcase ? V->Upcase[c] : c >= 'a' && c <= 'z' ? c - 32 : c; }

STATIC INTN CompareName (VOLUME *V, CONST CHAR16 *Name, UINTN Length, CONST UINT8 *Other, UINTN OtherLength)
{
  for (UINTN i = 0; i < Length && i < OtherLength; i++) { INTN d = (INTN)Upper (V, Name[i]) - Upper (V, Get16 (Other + i * 2)); if (d) return d; }
  return (INTN)Length - (INTN)OtherLength;
}

STATIC EFI_STATUS Lookup (VOLUME *V, UINT64 Directory, CONST CHAR16 *Name, UINTN Length, UINT64 *Reference, BOOLEAN *IsDirectory)
{
  STREAM Root, Nodes; UINT8 *Node = NULL, *E, *End; UINT32 Size = 0, Depth, EntrySize; EFI_STATUS S;
  SetMem (&Nodes, sizeof Nodes, 0);
  S = OpenStream (V, Directory, ATTR_ROOT, L"$I30", &Root, NULL);
  if (EFI_ERROR (S)) return S;
  S = EFI_VOLUME_CORRUPTED;
  if (!Root.Resident || Root.Size < 32) goto Out;
  Size = Get32 (Root.Resident + 8); E = Root.Resident + 16 + Get32 (Root.Resident + 16); End = Root.Resident + (UINTN)MIN (Root.Size, 16ull + Get32 (Root.Resident + 20));
  for (Depth = 0; Depth < 32; Depth++) {
    for (;; E += EntrySize) {
      if (E + 16 > End || (EntrySize = Get16 (E + 8)) < 16 || E + EntrySize > End) goto Out;
      if (Get16 (E + 12) & 2) break;                           /* the end of this node: everything larger is below it */
      if (EntrySize < 84 || 82 + E[80] * 2u > EntrySize) goto Out;
      INTN d = CompareName (V, Name, Length, E + 82, E[80]);
      if (d == 0) { *Reference = REFERENCE (E); *IsDirectory = (Get32 (E + 72) & 0x10000000) != 0; S = EFI_SUCCESS; goto Out; }
      if (d < 0) break;
    }
    if (!(Get16 (E + 12) & 1)) { S = EFI_NOT_FOUND; goto Out; }
    if (Node == NULL) {
      if (Size < 512 || Size > 0x10000 || (Size & 511) || (Node = Alloc (Size)) == NULL) goto Out;
      S = OpenStream (V, Directory, ATTR_ALLOC, L"$I30", &Nodes, NULL); if (EFI_ERROR (S)) goto Out;
      S = EFI_VOLUME_CORRUPTED;
    }
    UINT64 Vcn = Get64 (E + EntrySize - 8);                    /* in clusters, or in blocks of 512 if a node is smaller than a cluster */
    if (EFI_ERROR (ReadStream (V, &Nodes, LShiftU64 (Vcn, Size >= (1u << V->ClusterShift) ? V->ClusterShift : 9), Node, Size)) || !Fixup (Node, Size, "INDX")) goto Out;
    E = Node + 24 + Get32 (Node + 24); End = Node + MIN (Size, 24 + Get32 (Node + 28));
    if (E < Node || E > End) goto Out;
  }
Out:
  CloseStream (&Root); CloseStream (&Nodes); Release (Node);
  return S;
}

/* ---- the firmware's file protocol ---- */
STATIC EFI_STATUS NewFile (VOLUME *V, UINT64 Reference, CONST CHAR16 *Name, UINTN Length, EFI_FILE_PROTOCOL **Out);

STATIC EFI_STATUS EFIAPI NtfsOpen (EFI_FILE_PROTOCOL *This, EFI_FILE_PROTOCOL **New, CHAR16 *Path, UINT64 Mode, UINT64 Attributes)
{
  NTFS_FILE *F = (NTFS_FILE *)This; UINT64 At = F->Reference; BOOLEAN Directory = F->Directory; CONST CHAR16 *Last = F->Name; UINTN Length = StrLen (Last); EFI_STATUS S;
  if (Mode != EFI_FILE_MODE_READ) return EFI_WRITE_PROTECTED;
  if (*Path == '\\') { At = FILE_ROOT; Directory = TRUE; Last = L""; Length = 0; }
  for (;;) {
    while (*Path == '\\') Path++;
    if (*Path == 0) break;
    for (Last = Path, Length = 0; *Path && *Path != '\\'; Path++) Length++;
    if (Length == 1 && *Last == '.') continue;
    if (!Directory || Length > 255) return EFI_NOT_FOUND;
    S = Lookup (F->V, At, Last, Length, &At, &Directory); if (EFI_ERROR (S)) return S;
  }
  return NewFile (F->V, At, Last, Length, New);
}

STATIC EFI_STATUS EFIAPI NtfsClose (EFI_FILE_PROTOCOL *This) { NTFS_FILE *F = (NTFS_FILE *)This; CloseStream (&F->Data); Release (F->Unit); Release (F->Packed); Release (F); return EFI_SUCCESS; }
STATIC EFI_STATUS EFIAPI NtfsRead (EFI_FILE_PROTOCOL *This, UINTN *Size, VOID *Buf)
{
  NTFS_FILE *F = (NTFS_FILE *)This; EFI_STATUS S;
  if (F->Directory) return EFI_UNSUPPORTED;
  if (F->Position >= F->Data.Size) { *Size = 0; return EFI_SUCCESS; }
  if (*Size > F->Data.Size - F->Position) *Size = (UINTN)(F->Data.Size - F->Position);
  S = F->Data.UnitShift ? ReadCompressed (F, F->Position, Buf, *Size) : ReadStream (F->V, &F->Data, F->Position, Buf, *Size);
  if (!EFI_ERROR (S)) F->Position += *Size;
  return S;
}
STATIC EFI_STATUS EFIAPI NtfsGetPosition (EFI_FILE_PROTOCOL *This, UINT64 *At) { *At = ((NTFS_FILE *)This)->Position; return EFI_SUCCESS; }
STATIC EFI_STATUS EFIAPI NtfsSetPosition (EFI_FILE_PROTOCOL *This, UINT64 At) { NTFS_FILE *F = (NTFS_FILE *)This; F->Position = At == ~0ull ? F->Data.Size : At; return EFI_SUCCESS; }
STATIC EFI_STATUS EFIAPI NtfsGetInfo (EFI_FILE_PROTOCOL *This, EFI_GUID *Type, UINTN *Size, VOID *Buf)
{
  NTFS_FILE *F = (NTFS_FILE *)This; EFI_FILE_INFO *I = Buf; UINTN Need = SIZE_OF_EFI_FILE_INFO + StrSize (F->Name);
  if (!CompareGuid (Type, &gEfiFileInfoGuid)) return EFI_UNSUPPORTED;
  if (*Size < Need) { *Size = Need; return EFI_BUFFER_TOO_SMALL; }
  SetMem (I, Need, 0); *Size = I->Size = Need; I->FileSize = I->PhysicalSize = F->Data.Size; I->Attribute = EFI_FILE_READ_ONLY | (F->Directory ? EFI_FILE_DIRECTORY : 0);
  CopyMem (I->FileName, F->Name, StrSize (F->Name));
  return EFI_SUCCESS;
}
STATIC EFI_STATUS EFIAPI NtfsDelete (EFI_FILE_PROTOCOL *This) { NtfsClose (This); return EFI_WARN_DELETE_FAILURE; }
STATIC EFI_STATUS EFIAPI NtfsWrite (EFI_FILE_PROTOCOL *This, UINTN *Size, VOID *Buf) { return EFI_WRITE_PROTECTED; }
STATIC EFI_STATUS EFIAPI NtfsSetInfo (EFI_FILE_PROTOCOL *This, EFI_GUID *Type, UINTN Size, VOID *Buf) { return EFI_WRITE_PROTECTED; }
STATIC EFI_STATUS EFIAPI NtfsFlush (EFI_FILE_PROTOCOL *This) { return EFI_SUCCESS; }

STATIC EFI_STATUS NewFile (VOLUME *V, UINT64 Reference, CONST CHAR16 *Name, UINTN Length, EFI_FILE_PROTOCOL **Out)
{
  STATIC CONST EFI_FILE_PROTOCOL Calls = { EFI_FILE_PROTOCOL_REVISION, NtfsOpen, NtfsClose, NtfsDelete, NtfsRead, NtfsWrite, NtfsGetPosition, NtfsSetPosition, NtfsGetInfo, NtfsSetInfo, NtfsFlush };
  NTFS_FILE *F = Alloc (sizeof *F); EFI_STATUS S;
  if (F == NULL) return EFI_OUT_OF_RESOURCES;
  CopyMem (&F->File, &Calls, sizeof Calls); F->V = V; F->Reference = Reference; CopyMem (F->Name, Name, Length * sizeof (CHAR16));
  S = OpenStream (V, Reference, ATTR_DATA, L"", &F->Data, &F->Directory);
  if (S == EFI_NOT_FOUND && F->Directory) S = EFI_SUCCESS;     /* has no data */
  if (EFI_ERROR (S)) { Release (F); return S; }
  *Out = &F->File;
  return EFI_SUCCESS;
}
STATIC EFI_STATUS EFIAPI NtfsOpenVolume (EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This, EFI_FILE_PROTOCOL **Root) { return NewFile ((VOLUME *)This, FILE_ROOT, L"", 0, Root); }

STATIC EFI_STATUS Mount (EFI_HANDLE H, EFI_BLOCK_IO_PROTOCOL *Bio)
{
  VOLUME *V = Alloc (sizeof *V); UINT8 *B, *R = NULL; UINT32 Sector, Cluster, n; STREAM Up; EFI_STATUS S = EFI_UNSUPPORTED;
  if (V == NULL) return EFI_OUT_OF_RESOURCES;
  V->Bio = Bio;
  if (EFI_ERROR (gBS->AllocatePool (EfiBootServicesData, BOUNCE + 4096, (VOID **)&B))) { Release (V); return EFI_OUT_OF_RESOURCES; }
  V->Bounce = (UINT8 *)(((UINTN)B + 4095) & ~(UINTN)4095);     /* stays with the volume */
  S = Bio->ReadBlocks (Bio, Bio->Media->MediaId, 0, MAX (512, Bio->Media->BlockSize), V->Bounce); if (EFI_ERROR (S)) goto Bad;
  S = EFI_UNSUPPORTED;
  { UINT8 *P = V->Bounce;
    if (CompareMem (P + 3, "NTFS    ", 8) != 0 || Get16 (P + 510) != 0xAA55) goto Bad;
    Sector = Get16 (P + 11); Cluster = Sector * (P[13] <= 128 ? P[13] : 1u << (256 - P[13]));
    if (Sector < 512 || Sector > 4096 || (Sector & (Sector - 1)) || Cluster < Sector || Cluster > 0x200000 || (Cluster & (Cluster - 1))) goto Bad;
    V->ClusterShift = (UINT32)HighBitSet32 (Cluster); V->Clusters = RShiftU64 (MultU64x32 (Get64 (P + 40), Sector), V->ClusterShift);
    V->RecordSize = (INT8)P[64] > 0 ? P[64] << V->ClusterShift : 1u << -(INT8)P[64];
    if (V->RecordSize < 512 || V->RecordSize > 0x10000 || Get64 (P + 48) >= V->Clusters) goto Bad;
    /* the first record of the table describes the table itself: enough of it to read that record, then all of it */
    n = (V->RecordSize + Cluster - 1) >> V->ClusterShift;
    if ((V->Mft.Runs = Alloc (sizeof (RUN))) == NULL || (R = Alloc (V->RecordSize)) == NULL) { S = EFI_OUT_OF_RESOURCES; goto Bad; }
    V->Mft.Runs[0].Lcn = Get64 (P + 48); V->Mft.Runs[0].Count = n; V->Mft.RunCount = V->Mft.RunMax = 1;
  }
  { STREAM Mft, Rest;
    S = ReadRecord (V, FILE_MFT, R); if (EFI_ERROR (S)) goto Bad;
    SetMem (&Mft, sizeof Mft, 0);
    S = AddAttribute (V, R, ATTR_DATA, L"", 0, &Mft); if (EFI_ERROR (S) || Mft.Resident) { CloseStream (&Mft); S = EFI_VOLUME_CORRUPTED; goto Bad; }
    CloseStream (&V->Mft); V->Mft = Mft;                       /* the records that describe the rest are in this first piece */
    if (!EFI_ERROR (OpenStream (V, FILE_MFT, ATTR_DATA, L"", &Rest, NULL))) { STREAM Old = V->Mft; V->Mft = Rest; CloseStream (&Old); }
  }
  if (!EFI_ERROR (OpenStream (V, FILE_UPCASE, ATTR_DATA, L"", &Up, NULL))) {
    if (Up.Size == 0x20000 && (V->Upcase = Alloc (0x20000)) != NULL && EFI_ERROR (ReadStream (V, &Up, 0, (UINT8 *)V->Upcase, 0x20000))) { Release (V->Upcase); V->Upcase = NULL; }
    CloseStream (&Up);
  }
  V->Fs.Revision = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_REVISION; V->Fs.OpenVolume = NtfsOpenVolume;
  S = gBS->InstallMultipleProtocolInterfaces (&H, &gEfiSimpleFileSystemProtocolGuid, &V->Fs, NULL);
  if (!EFI_ERROR (S)) { Release (R); return S; }
Bad:
  Release (R); Release (V->Upcase); CloseStream (&V->Mft); Release (B); Release (V);
  return S;
}

BOOLEAN NtfsIs (EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *Fs) { return Fs->OpenVolume == NtfsOpenVolume; }

VOID NtfsMountAll (VOID)
{
  EFI_HANDLE *H; UINTN N, i; EFI_BLOCK_IO_PROTOCOL *Bio; VOID *Any; EFI_STATUS S;
  if (EFI_ERROR (gBS->LocateHandleBuffer (ByProtocol, &gEfiBlockIoProtocolGuid, NULL, &N, &H))) return;
  for (i = 0; i < N; i++) {
    if (EFI_ERROR (gBS->HandleProtocol (H[i], &gEfiBlockIoProtocolGuid, (VOID **)&Bio)) || !Bio->Media->MediaPresent || Bio->Media->BlockSize > 4096) continue;
    if (!EFI_ERROR (gBS->HandleProtocol (H[i], &gEfiSimpleFileSystemProtocolGuid, &Any))) continue;      /* the firmware can do it */
    S = Mount (H[i], Bio);
    if (S != EFI_UNSUPPORTED) Print (L"  NTFS on %s: %r\n", Bio->Media->LogicalPartition ? L"a partition" : L"a disk", S);
  }
  gBS->FreePool (H);
}
