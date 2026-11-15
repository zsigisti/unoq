/* Just enough UEFI for a loader. Calling convention on AArch64 is AAPCS64. */
#ifndef _EFI_H_
#define _EFI_H_

#include <sys/param.h>

typedef uint64_t	EFI_STATUS;
typedef void		*EFI_HANDLE;
typedef uint16_t	CHAR16;
typedef uint64_t	UINTN;
typedef uint64_t	EFI_PHYSICAL_ADDRESS;

#define EFI_SUCCESS		0
#define EFI_ERR			0x8000000000000000ULL
#define EFI_BUFFER_TOO_SMALL	(EFI_ERR | 5)
#define EFI_INVALID_PARAMETER	(EFI_ERR | 2)
#define EFI_ERROR(s)		(((int64_t)(s)) < 0)

typedef struct { uint32_t a; uint16_t b, c; uint8_t d[8]; } EFI_GUID;

typedef struct {
	uint64_t	Signature;
	uint32_t	Revision, HeaderSize, CRC32, Reserved;
} EFI_TABLE_HEADER;

typedef struct SIMPLE_TEXT_OUTPUT {
	void		*Reset;
	EFI_STATUS	(*OutputString)(struct SIMPLE_TEXT_OUTPUT *, CHAR16 *);
} SIMPLE_TEXT_OUTPUT;

enum { AllocateAnyPages, AllocateMaxAddress, AllocateAddress };
enum {
	EfiReservedMemoryType, EfiLoaderCode, EfiLoaderData,
	EfiBootServicesCode, EfiBootServicesData, EfiRuntimeServicesCode,
	EfiRuntimeServicesData, EfiConventionalMemory, EfiUnusableMemory,
	EfiACPIReclaimMemory, EfiACPIMemoryNVS, EfiMemoryMappedIO,
	EfiMemoryMappedIOPortSpace, EfiPalCode, EfiPersistentMemory
};

typedef struct {
	uint32_t		Type;
	uint32_t		Pad;
	EFI_PHYSICAL_ADDRESS	PhysicalStart;
	uint64_t		VirtualStart;
	uint64_t		NumberOfPages;
	uint64_t		Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef struct {
	EFI_TABLE_HEADER Hdr;
	void	*RaiseTPL, *RestoreTPL;
	EFI_STATUS (*AllocatePages)(int, int, UINTN, EFI_PHYSICAL_ADDRESS *);
	EFI_STATUS (*FreePages)(EFI_PHYSICAL_ADDRESS, UINTN);
	EFI_STATUS (*GetMemoryMap)(UINTN *, EFI_MEMORY_DESCRIPTOR *, UINTN *,
	    UINTN *, uint32_t *);
	EFI_STATUS (*AllocatePool)(int, UINTN, void **);
	EFI_STATUS (*FreePool)(void *);
	void	*CreateEvent, *SetTimer, *WaitForEvent, *SignalEvent,
		*CloseEvent, *CheckEvent;
	void	*InstallProtocolInterface, *ReinstallProtocolInterface,
		*UninstallProtocolInterface;
	EFI_STATUS (*HandleProtocol)(EFI_HANDLE, EFI_GUID *, void **);
	void	*Reserved, *RegisterProtocolNotify, *LocateHandle,
		*LocateDevicePath, *InstallConfigurationTable;
	void	*LoadImage, *StartImage, *Exit, *UnloadImage;
	EFI_STATUS (*ExitBootServices)(EFI_HANDLE, UINTN);
	void	*GetNextMonotonicCount;
	EFI_STATUS (*Stall)(UINTN);
} EFI_BOOT_SERVICES;

typedef struct {
	EFI_GUID	VendorGuid;
	void		*VendorTable;
} EFI_CONFIGURATION_TABLE;

typedef struct {
	EFI_TABLE_HEADER	Hdr;
	CHAR16			*FirmwareVendor;
	uint32_t		FirmwareRevision;
	EFI_HANDLE		ConsoleInHandle;
	void			*ConIn;
	EFI_HANDLE		ConsoleOutHandle;
	SIMPLE_TEXT_OUTPUT	*ConOut;
	EFI_HANDLE		StandardErrorHandle;
	SIMPLE_TEXT_OUTPUT	*StdErr;
	void			*RuntimeServices;
	EFI_BOOT_SERVICES	*BootServices;
	UINTN			NumberOfTableEntries;
	EFI_CONFIGURATION_TABLE	*ConfigurationTable;
} EFI_SYSTEM_TABLE;

typedef struct {
	uint32_t		Revision;
	EFI_HANDLE		ParentHandle;
	EFI_SYSTEM_TABLE	*SystemTable;
	EFI_HANDLE		DeviceHandle;
	void			*FilePath;
	void			*Reserved;
	uint32_t		LoadOptionsSize;
	void			*LoadOptions;
	void			*ImageBase;
	uint64_t		ImageSize;
} EFI_LOADED_IMAGE;

typedef struct EFI_FILE {
	uint64_t Revision;
	EFI_STATUS (*Open)(struct EFI_FILE *, struct EFI_FILE **, CHAR16 *,
	    uint64_t mode, uint64_t attr);
	EFI_STATUS (*Close)(struct EFI_FILE *);
	EFI_STATUS (*Delete)(struct EFI_FILE *);
	EFI_STATUS (*Read)(struct EFI_FILE *, UINTN *, void *);
	EFI_STATUS (*Write)(struct EFI_FILE *, UINTN *, void *);
	void	*GetPosition, *SetPosition, *GetInfo, *SetInfo;
	EFI_STATUS (*Flush)(struct EFI_FILE *);
} EFI_FILE;

typedef struct EFI_SIMPLE_FS {
	uint64_t Revision;
	EFI_STATUS (*OpenVolume)(struct EFI_SIMPLE_FS *, EFI_FILE **);
} EFI_SIMPLE_FS;

#define FILE_MODE_READ		0x1ULL
#define FILE_MODE_WRITE		0x2ULL
#define FILE_MODE_CREATE	0x8000000000000000ULL

#define SIMPLE_FS_GUID \
	{ 0x964e5b22, 0x6459, 0x11d2, \
	  { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }

#define LOADED_IMAGE_GUID \
	{ 0x5b1b31a1, 0x9562, 0x11d2, \
	  { 0x8e, 0x3f, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } }
#define FDT_TABLE_GUID \
	{ 0xb1b621d5, 0xf19c, 0x41a5, \
	  { 0x83, 0x0b, 0xd9, 0x15, 0x2c, 0x69, 0xaa, 0xe0 } }

#endif
