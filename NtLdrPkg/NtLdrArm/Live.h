/* a compressed picture of a disk, in memory: see Live.c */
#define LIVE_PIECES 32
typedef struct { UINT32 Sectors, Pieces; struct { UINT32 Base, Sectors; } Piece[LIVE_PIECES]; } LIVE_RAM;       /* what the kernel gets, 'RSDK' */
BOOLEAN LiveLoad (EFI_FILE_PROTOCOL *Root, LIVE_RAM *Ram);
extern EFI_HANDLE gLiveDisk;                                                                                /* NULL: not started from one */
BOOLEAN IsLiveHandle (EFI_HANDLE H);                                                                          /* the disk or one of its partitions */
/* The display (NtLdrArm.c) */
EFI_GRAPHICS_OUTPUT_PROTOCOL *Screen (VOID);
