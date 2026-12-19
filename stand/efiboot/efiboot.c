/*
 * efiboot: the EFI application systemd-boot (or any UEFI) starts.
 *
 * It carries the kernel ELF inside itself, copies it to a 2 MiB aligned
 * physical region, builds the kernel's first translation tables (DMAP of
 * RAM, kernel image at KERNBASE, identity map of the image in TTBR0),
 * records the memory map, exits boot services and jumps to the kernel's
 * physical entry point.
 */
#include <sys/param.h>
#include <machine/bootinfo.h>
#include <machine/pte.h>
#include "efi.h"

extern const uint8_t kernel_elf[], kernel_elf_end[];

static EFI_SYSTEM_TABLE		*ST;
static EFI_BOOT_SERVICES	*BS;

/* ---------- tiny libc ---------- */

static void *
memset(void *d, int c, size_t n)
{
	uint8_t *p = d;
	while (n--)
		*p++ = (uint8_t)c;
	return d;
}

static void *
memcpy(void *d, const void *s, size_t n)
{
	uint8_t *p = d;
	const uint8_t *q = s;
	while (n--)
		*p++ = *q++;
	return d;
}

/* clang may emit calls to these */
void *__memset(void *d, int c, size_t n) __attribute__((alias("memset")));

/*
 * Everything printed also goes to \EFI\unoq\efiboot.log (rewritten by
 * log_flush at each stage), since U-Boot's console is not visible.
 */
static char logbuf[8192];
static size_t loglen;
static EFI_HANDLE log_image;

static void
log_flush(void)
{
	EFI_GUID lip = LOADED_IMAGE_GUID, fsg = SIMPLE_FS_GUID;
	EFI_LOADED_IMAGE *li;
	EFI_SIMPLE_FS *fs;
	EFI_FILE *root, *f;
	UINTN n = loglen;

	if (log_image == NULL ||
	    BS->HandleProtocol(log_image, &lip, (void **)&li) != EFI_SUCCESS ||
	    BS->HandleProtocol(li->DeviceHandle, &fsg, (void **)&fs) !=
	    EFI_SUCCESS || fs->OpenVolume(fs, &root) != EFI_SUCCESS)
		return;
	if (root->Open(root, &f, (CHAR16 *)L"\\EFI\\unoq\\efiboot.log",
	    FILE_MODE_READ | FILE_MODE_WRITE, 0) == EFI_SUCCESS)
		f->Delete(f);
	if (root->Open(root, &f, (CHAR16 *)L"\\EFI\\unoq\\efiboot.log",
	    FILE_MODE_READ | FILE_MODE_WRITE | FILE_MODE_CREATE, 0) ==
	    EFI_SUCCESS) {
		f->Write(f, &n, logbuf);
		f->Close(f);
	}
	root->Close(root);
}

static void
puts16(const char *s)
{
	CHAR16 buf[160];
	size_t i = 0;

	for (const char *t = s; *t && loglen < sizeof(logbuf); t++)
		logbuf[loglen++] = *t;

	while (*s) {
		if (*s == '\n' && i < nitems(buf) - 2)
			buf[i++] = '\r';
		buf[i++] = (CHAR16)*s++;
		if (i >= nitems(buf) - 2) {
			buf[i] = 0;
			ST->ConOut->OutputString(ST->ConOut, buf);
			i = 0;
		}
	}
	buf[i] = 0;
	ST->ConOut->OutputString(ST->ConOut, buf);
}

static void
puthex(uint64_t v)
{
	char b[19];
	int i;

	b[0] = '0';
	b[1] = 'x';
	for (i = 0; i < 16; i++)
		b[2 + i] = "0123456789abcdef"[(v >> (60 - 4 * i)) & 0xf];
	b[18] = 0;
	puts16(b);
}

static void __attribute__((noreturn))
fail(const char *why, EFI_STATUS st)
{
	puts16("efiboot: ");
	puts16(why);
	puts16(" status=");
	puthex(st);
	puts16("\n");
	log_flush();
	for (;;)
		BS->Stall(1000000);
}

static int
guid_eq(const EFI_GUID *a, const EFI_GUID *b)
{
	const uint8_t *x = (const uint8_t *)a, *y = (const uint8_t *)b;
	for (int i = 0; i < 16; i++)
		if (x[i] != y[i])
			return 0;
	return 1;
}

/* ---------- ELF ---------- */

typedef struct {
	uint8_t		e_ident[16];
	uint16_t	e_type, e_machine;
	uint32_t	e_version;
	uint64_t	e_entry, e_phoff, e_shoff;
	uint32_t	e_flags;
	uint16_t	e_ehsize, e_phentsize, e_phnum, e_shentsize, e_shnum,
			e_shstrndx;
} Elf64_Ehdr;

typedef struct {
	uint32_t	p_type, p_flags;
	uint64_t	p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_align;
} Elf64_Phdr;

#define PT_LOAD	1

/* ---------- page tables ---------- */

static uint64_t	pt_pool, pt_pool_end, pt_next;

static uint64_t *
pt_alloc(void)
{
	if (pt_next >= pt_pool_end)
		fail("page table pool exhausted", 0);
	uint64_t *p = (uint64_t *)pt_next;
	pt_next += PAGE_SIZE;
	memset(p, 0, PAGE_SIZE);
	return p;
}

/*
 * Map [va, va+len) -> pa with the given leaf attributes, using 2M blocks
 * where alignment allows.  39-bit VA: L1 (1G) -> L2 (2M) -> L3 (4K).
 */
static void
map_range(uint64_t *l1, uint64_t va, uint64_t pa, uint64_t len, uint64_t attr)
{
	while (len > 0) {
		unsigned i1 = (va >> L1_SHIFT) & Ln_ADDR_MASK;
		unsigned i2 = (va >> L2_SHIFT) & Ln_ADDR_MASK;
		unsigned i3 = (va >> L3_SHIFT) & Ln_ADDR_MASK;
		uint64_t *l2, *l3;

		if ((l1[i1] & ATTR_DESCR_MASK) != L1_TABLE)
			l1[i1] = (uint64_t)pt_alloc() | L1_TABLE;
		l2 = (uint64_t *)(l1[i1] & ATTR_ADDR_MASK);

		if (((va | pa) & L2_OFFSET) == 0 && len >= L2_SIZE &&
		    l2[i2] == 0) {
			l2[i2] = pa | attr | L2_BLOCK;
			va += L2_SIZE;
			pa += L2_SIZE;
			len -= L2_SIZE;
			continue;
		}
		if ((l2[i2] & ATTR_DESCR_MASK) == L2_BLOCK) {
			/* already covered by a block (overlapping regions) */
			uint64_t skip = L2_SIZE - (va & L2_OFFSET);
			if (skip > len)
				skip = len;
			va += skip;
			pa += skip;
			len -= skip;
			continue;
		}
		if ((l2[i2] & ATTR_DESCR_MASK) != L2_TABLE)
			l2[i2] = (uint64_t)pt_alloc() | L2_TABLE;
		l3 = (uint64_t *)(l2[i2] & ATTR_ADDR_MASK);
		l3[i3] = pa | attr | L3_PAGE;
		va += PAGE_SIZE;
		pa += PAGE_SIZE;
		len -= PAGE_SIZE;
	}
}

static void
dcache_clean_range(uint64_t start, uint64_t len)
{
	uint64_t ctr, line, end = start + len;

	__asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
	line = 4ULL << ((ctr >> 16) & 0xf);
	for (start &= ~(line - 1); start < end; start += line)
		__asm volatile("dc civac, %0" :: "r"(start) : "memory");
	__asm volatile("dsb sy" ::: "memory");
}

static int
is_ram(uint32_t type)
{
	switch (type) {
	case EfiLoaderCode: case EfiLoaderData:
	case EfiBootServicesCode: case EfiBootServicesData:
	case EfiConventionalMemory: case EfiACPIReclaimMemory:
	case EfiRuntimeServicesCode: case EfiRuntimeServicesData:
	case EfiPersistentMemory:
		return 1;
	}
	return 0;
}

/* ---------- one-shot boot ---------- */

/*
 * "oneshot": replace \loader\loader.conf with \EFI\unoq\loader.conf.orig
 * before the kernel starts, so the next reset boots the previous default
 * (Debian) no matter what happens to us.  Works without EFI variables.
 */
static void
oneshot_restore(EFI_HANDLE image)
{
	EFI_GUID lip = LOADED_IMAGE_GUID, fsg = SIMPLE_FS_GUID;
	EFI_LOADED_IMAGE *li;
	EFI_SIMPLE_FS *fs;
	EFI_FILE *root, *src, *dst;
	static char buf[8192];
	UINTN n = sizeof(buf);

	if (BS->HandleProtocol(image, &lip, (void **)&li) != EFI_SUCCESS ||
	    BS->HandleProtocol(li->DeviceHandle, &fsg, (void **)&fs) !=
	    EFI_SUCCESS || fs->OpenVolume(fs, &root) != EFI_SUCCESS) {
		puts16("efiboot: oneshot: no file system\n");
		return;
	}
	if (root->Open(root, &src, (CHAR16 *)L"\\EFI\\unoq\\loader.conf.orig",
	    FILE_MODE_READ, 0) != EFI_SUCCESS) {
		puts16("efiboot: oneshot: no saved loader.conf\n");
		return;
	}
	if (src->Read(src, &n, buf) != EFI_SUCCESS)
		n = 0;
	src->Close(src);
	if (n == 0)
		return;
	/* delete + recreate so the file is truncated */
	if (root->Open(root, &dst, (CHAR16 *)L"\\loader\\loader.conf",
	    FILE_MODE_READ | FILE_MODE_WRITE, 0) == EFI_SUCCESS)
		dst->Delete(dst);
	if (root->Open(root, &dst, (CHAR16 *)L"\\loader\\loader.conf",
	    FILE_MODE_READ | FILE_MODE_WRITE | FILE_MODE_CREATE, 0) !=
	    EFI_SUCCESS) {
		puts16("efiboot: oneshot: cannot rewrite loader.conf\n");
		return;
	}
	dst->Write(dst, &n, buf);
	dst->Flush(dst);
	dst->Close(dst);
	root->Close(root);
	puts16("efiboot: oneshot: next boot uses the previous default\n");
}

/* ---------- A/B: try a new loader once ---------- */

typedef EFI_STATUS (*load_image_t)(uint8_t, EFI_HANDLE, void *, void *,
    UINTN, EFI_HANDLE *);
typedef EFI_STATUS (*start_image_t)(EFI_HANDLE, UINTN *, CHAR16 **);

#define TRY_MAX		(128ULL << 20)	/* largest loader we chainload */

/*
 * Initrd for a Linux EFI-stub kernel the try flag names: the
 * LINUX_EFI_INITRD_MEDIA_GUID LoadFile2 protocol (what systemd-boot and
 * GRUB provide; the stub asks for it before any initrd= option, which
 * doesn't survive a zboot image's inner load anyway).
 */
typedef EFI_STATUS (*install_proto_t)(EFI_HANDLE *, EFI_GUID *, int, void *);
static struct {
	uint8_t		type, subtype, len[2];
	EFI_GUID	guid;
	uint8_t		etype, esubtype, elen[2];
} __attribute__((packed)) initrd_dp = {
	4, 3, { 20, 0 },		/* media, vendor */
	{ 0x5568e427, 0x68fc, 0x4f3d,
	    { 0xac, 0x74, 0xca, 0x55, 0x52, 0x31, 0xcc, 0x68 } },
	0x7f, 0xff, { 4, 0 },		/* end */
};
static uint64_t initrd_buf;
static UINTN initrd_size;

static EFI_STATUS
initrd_loadfile(void *this, void *fp, uint8_t boot, UINTN *size, void *buf)
{
	if (size == NULL)
		return 2;			/* EFI_INVALID_PARAMETER */
	if (buf == NULL || *size < initrd_size) {
		*size = initrd_size;
		return 0x8000000000000005ULL;	/* EFI_BUFFER_TOO_SMALL */
	}
	memcpy(buf, (void *)initrd_buf, initrd_size);
	*size = initrd_size;
	return EFI_SUCCESS;
}
static struct { void *LoadFile; } initrd_lf2 = { (void *)initrd_loadfile };

static int
initrd_install(EFI_FILE *root, CHAR16 *path)
{
	EFI_GUID dpg = { 0x09576e91, 0x6d3f, 0x11d2,
	    { 0x8e, 0x39, 0x00, 0xa0, 0xc9, 0x69, 0x72, 0x3b } };
	EFI_GUID lf2g = { 0x4006c0c1, 0xfcb3, 0x403e,
	    { 0x99, 0x6d, 0x4a, 0x6c, 0x87, 0x24, 0xe0, 0x6d } };
	EFI_HANDLE h = NULL;
	EFI_FILE *f;
	UINTN n;

	if (root->Open(root, &f, path, FILE_MODE_READ, 0) != EFI_SUCCESS)
		return -1;
	if (EFI_ERROR(BS->AllocatePages(AllocateAnyPages, EfiLoaderData,
	    TRY_MAX / PAGE_SIZE, &initrd_buf))) {
		f->Close(f);
		return -1;
	}
	do {
		n = TRY_MAX - initrd_size < (1 << 20) ?
		    (UINTN)(TRY_MAX - initrd_size) : (1 << 20);
		if (f->Read(f, &n, (void *)(initrd_buf + initrd_size)) !=
		    EFI_SUCCESS)
			n = 0;
		initrd_size += n;
	} while (n > 0 && initrd_size < TRY_MAX);
	f->Close(f);
	if (((install_proto_t)BS->InstallProtocolInterface)(&h, &dpg, 0,
	    &initrd_dp) != EFI_SUCCESS ||
	    ((install_proto_t)BS->InstallProtocolInterface)(&h, &lf2g, 0,
	    &initrd_lf2) != EFI_SUCCESS)
		return -1;
	return 0;
}

/*
 * If \EFI\unoq\try exists, delete it and chainload \EFI\unoq\unoq.efi with
 * our own options.  A non-empty flag file names another image and its
 * command line instead, one per line (e.g. a Linux EFI-stub kernel with
 * "initrd=\EFI\lxbench\initrd ...": tools/linux-bench.sh).  The flag is gone before the new image runs, so a new
 * loader or kernel that dies in any way is never retried: the next reset
 * comes back here (the known-good loader) and boots normally.
 */
static void
try_chain(EFI_HANDLE image)
{
	EFI_GUID lip = LOADED_IMAGE_GUID, fsg = SIMPLE_FS_GUID;
	EFI_LOADED_IMAGE *li, *cli;
	EFI_SIMPLE_FS *fs;
	EFI_FILE *root, *f;
	EFI_HANDLE child;
	uint64_t buf;
	UINTN size = 0, n;
	EFI_STATUS st;
	static char tf[1024];
	static CHAR16 tpath[256], topts[768], tinitrd[256];
	CHAR16 *path = (CHAR16 *)L"\\EFI\\unoq\\unoq.efi";
	UINTN nopts = 0;

	if (BS->HandleProtocol(image, &lip, (void **)&li) != EFI_SUCCESS ||
	    BS->HandleProtocol(li->DeviceHandle, &fsg, (void **)&fs) !=
	    EFI_SUCCESS || fs->OpenVolume(fs, &root) != EFI_SUCCESS)
		return;
	if (root->Open(root, &f, (CHAR16 *)L"\\EFI\\unoq\\try",
	    FILE_MODE_READ | FILE_MODE_WRITE, 0) != EFI_SUCCESS) {
		root->Close(root);
		return;
	}
	n = sizeof(tf) - 1;
	if (f->Read(f, &n, tf) != EFI_SUCCESS)
		n = 0;
	tf[n] = 0;
	f->Delete(f);		/* closes it; never retried */
	if (n > 0 && tf[0] == '\\') {
		/* "image\ncmdline\n" */
		UINTN i = 0, j = 0;
		while (tf[i] && tf[i] != '\n' && j < nitems(tpath) - 1)
			tpath[j++] = (CHAR16)tf[i++];
		tpath[j] = 0;
		path = tpath;
		if (tf[i] == '\n')
			i++;
		while (tf[i] && tf[i] != '\n' && nopts < nitems(topts) - 1)
			topts[nopts++] = (CHAR16)tf[i++];
		topts[nopts++] = 0;
		if (tf[i] == '\n')
			i++;
		for (j = 0; tf[i] && tf[i] != '\n' && j < nitems(tinitrd) - 1;)
			tinitrd[j++] = (CHAR16)tf[i++];
		tinitrd[j] = 0;
	}
	puts16(path == tpath ? "efiboot: try flag names an image, starting it once\n" :
	    "efiboot: try flag found, starting \\EFI\\unoq\\unoq.efi once\n");
	if (root->Open(root, &f, path, FILE_MODE_READ, 0) != EFI_SUCCESS) {
		puts16("efiboot: try: image not found\n");
		root->Close(root);
		return;
	}
	st = BS->AllocatePages(AllocateAnyPages, EfiLoaderData,
	    TRY_MAX / PAGE_SIZE, &buf);
	if (EFI_ERROR(st)) {
		f->Close(f);
		root->Close(root);
		return;
	}
	do {
		n = TRY_MAX - size < (1 << 20) ? (UINTN)(TRY_MAX - size) : (1 << 20);
		if (f->Read(f, &n, (void *)(buf + size)) != EFI_SUCCESS)
			n = 0;
		size += n;
	} while (n > 0 && size < TRY_MAX);
	f->Close(f);
	if (tinitrd[0]) {
		puts16(initrd_install(root, tinitrd) == 0 ?
		    "efiboot: try: initrd ready (LoadFile2)\n" :
		    "efiboot: try: initrd failed\n");
	}
	root->Close(root);
	st = ((load_image_t)BS->LoadImage)(0, image, li->FilePath,
	    (void *)buf, size, &child);
	/*
	 * LoadImage made its own copy.  The buffer is LoaderData, which the
	 * kernel keeps reserved for good (BI_MEM_KERNEL), so a try boot
	 * would otherwise lose TRY_MAX of RAM.
	 */
	BS->FreePages(buf, TRY_MAX / PAGE_SIZE);
	if (EFI_ERROR(st)) {
		puts16("efiboot: try: LoadImage failed, booting the known-good kernel\n");
		return;
	}
	if (BS->HandleProtocol(child, &lip, (void **)&cli) == EFI_SUCCESS) {
		if (nopts) {
			cli->LoadOptions = topts;
			cli->LoadOptionsSize = nopts * sizeof(CHAR16);
		} else {
			cli->LoadOptions = li->LoadOptions;
			cli->LoadOptionsSize = li->LoadOptionsSize;
		}
		cli->DeviceHandle = li->DeviceHandle;
	}
	st = ((start_image_t)BS->StartImage)(child, NULL, NULL);
	puts16("efiboot: try: new loader returned, booting the known-good kernel\n");
}

/* Read a small file from the boot partition; returns bytes or -1. */
static long
esp_read(EFI_HANDLE image, CHAR16 *path, char *buf, UINTN max)
{
	EFI_GUID lip = LOADED_IMAGE_GUID, fsg = SIMPLE_FS_GUID;
	EFI_LOADED_IMAGE *li;
	EFI_SIMPLE_FS *fs;
	EFI_FILE *root, *f;
	UINTN n = max;

	if (BS->HandleProtocol(image, &lip, (void **)&li) != EFI_SUCCESS ||
	    BS->HandleProtocol(li->DeviceHandle, &fsg, (void **)&fs) !=
	    EFI_SUCCESS || fs->OpenVolume(fs, &root) != EFI_SUCCESS)
		return -1;
	if (root->Open(root, &f, path, FILE_MODE_READ, 0) != EFI_SUCCESS) {
		root->Close(root);
		return -1;
	}
	if (f->Read(f, &n, buf) != EFI_SUCCESS)
		n = 0;
	f->Close(f);
	root->Close(root);
	return (long)n;
}

static int
has_word(const char *s, const char *w)
{
	size_t l = 0;
	while (w[l])
		l++;
	for (const char *p = s; *p; p++) {
		if ((p == s || p[-1] == ' ') && p[0] == w[0]) {
			const char *q = p;
			size_t i = 0;
			while (i < l && q[i] == w[i])
				i++;
			if (i == l && (q[l] == 0 || q[l] == ' '))
				return 1;
		}
	}
	return 0;
}

/* ---------- /reserved-memory ---------- */

static int
memcmp(const void *a, const void *b, size_t n)
{
	const uint8_t *x = a, *y = b;

	for (; n > 0; n--, x++, y++)
		if (*x != *y)
			return *x - *y;
	return 0;
}

static uint32_t
be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | p[1] << 16 | p[2] << 8 | p[3];
}

static uint64_t
cells(const uint8_t *p, uint32_t n)
{
	uint64_t v = 0;

	while (n-- > 0) {
		v = v << 32 | be32(p);
		p += 4;
	}
	return v;
}

/*
 * U-Boot's EFI memory map does not cover every /reserved-memory region
 * (rmtfs, which the modem firmware writes on its own, shows up as plain
 * RAM), so a large kernel could be placed on top of one.  Claim them all
 * from UEFI before anything of ours is allocated.  Failures are fine: the
 * region was already reserved or is not RAM.
 */
static void
reserve_fdt_regions(const uint8_t *f)
{
	const uint8_t *st = f + be32(f + 8), *strs = f + be32(f + 12);
	const uint8_t *p = st;
	int depth = 0, in_rm = 0;
	uint32_t ac = 2, sc = 2, n = 0;

	if (be32(f) != 0xd00dfeed)
		return;
	for (;;) {
		uint32_t tok = be32(p);

		p += 4;
		if (tok == 1) {			/* BEGIN_NODE */
			const char *name = (const char *)p;
			size_t l = 0;

			while (name[l])
				l++;
			p += (l + 4) & ~3UL;
			depth++;
			if (depth == 2 && l >= 15 &&
			    memcmp(name, "reserved-memory", 15) == 0 &&
			    (name[15] == 0 || name[15] == '@'))
				in_rm = 1;
		} else if (tok == 2) {		/* END_NODE */
			if (depth == 2)
				in_rm = 0;
			depth--;
		} else if (tok == 3) {		/* PROP */
			uint32_t len = be32(p), off = be32(p + 4);
			const char *pn = (const char *)strs + off;
			const uint8_t *v = p + 8;

			p += 8 + ((len + 3) & ~3U);
			if (!in_rm)
				continue;
			if (depth == 2 && memcmp(pn, "#address-cells", 15) == 0)
				ac = be32(v);
			else if (depth == 2 && memcmp(pn, "#size-cells", 12) == 0)
				sc = be32(v);
			else if (depth == 3 && memcmp(pn, "reg", 4) == 0) {
				for (uint32_t o = 0; o + 4 * (ac + sc) <= len;
				    o += 4 * (ac + sc)) {
					uint64_t a = cells(v + o, ac);
					uint64_t sz = cells(v + o + 4 * ac, sc);
					uint64_t pa = a & ~(uint64_t)(PAGE_SIZE - 1);
					uint64_t np = howmany(a + sz - pa, PAGE_SIZE);

					if (!EFI_ERROR(BS->AllocatePages(
					    AllocateAddress, EfiReservedMemoryType,
					    np, &pa)))
						n++;
				}
			}
		} else if (tok == 4)		/* NOP */
			continue;
		else
			break;			/* END or garbage */
	}
	if (n > 0) {
		puts16("efiboot: reserved-memory regions claimed: ");
		puthex(n);
		puts16("\n");
	}
}

/* ---------- main ---------- */

typedef void (*kentry_t)(uint64_t bootinfo_pa);

EFI_STATUS
efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab)
{
	EFI_GUID lip_guid = LOADED_IMAGE_GUID, fdt_guid = FDT_TABLE_GUID;
	EFI_LOADED_IMAGE *li = NULL;
	const Elf64_Ehdr *eh = (const Elf64_Ehdr *)kernel_elf;
	const Elf64_Phdr *ph;
	struct bootinfo *bi;
	uint64_t kva_lo = ~0ULL, kva_hi = 0, kpa, kpa_raw, kpages, kspan;
	uint64_t bi_pa, el, map_size, desc_size, map_key;
	uint64_t *ttbr1, *ttbr0;
	EFI_MEMORY_DESCRIPTOR *mmap = NULL;
	uint32_t desc_ver;
	EFI_STATUS st;
	int i;

	ST = systab;
	BS = systab->BootServices;
	puts16("efiboot: starting\n");
	try_chain(image);
	log_image = image;
	for (UINTN t = 0; t < systab->NumberOfTableEntries; t++)
		if (guid_eq(&systab->ConfigurationTable[t].VendorGuid,
		    &fdt_guid))
			reserve_fdt_regions(
			    systab->ConfigurationTable[t].VendorTable);
	puts16("efiboot: reserved-memory pass done\n");
	for (UINTN t = 0; t < systab->NumberOfTableEntries; t++)
		if (guid_eq(&systab->ConfigurationTable[t].VendorGuid,
		    &fdt_guid)) {
			const uint8_t *f = systab->ConfigurationTable[t].VendorTable;
			puts16("efiboot: firmware fdt at ");
			puthex((uint64_t)f);
			puts16(" size ");
			puthex(be32(f + 4));
			puts16("\n");
		}

	__asm volatile("mrs %0, CurrentEL" : "=r"(el));
	el = (el >> 2) & 3;

	if (eh->e_ident[0] != 0x7f || eh->e_ident[1] != 'E' ||
	    eh->e_machine != 183 /* EM_AARCH64 */)
		fail("embedded kernel is not an AArch64 ELF", 0);

	ph = (const Elf64_Phdr *)(kernel_elf + eh->e_phoff);
	for (i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD)
			continue;
		if (ph[i].p_vaddr < kva_lo)
			kva_lo = ph[i].p_vaddr;
		if (ph[i].p_vaddr + ph[i].p_memsz > kva_hi)
			kva_hi = ph[i].p_vaddr + ph[i].p_memsz;
	}
	if (kva_lo != KERNBASE)
		fail("kernel not linked at KERNBASE", kva_lo);

	/*
	 * Image plus 2 MiB of slack the kernel uses for its boot stack and
	 * early allocations, rounded to 2 MiB.
	 */
	kspan = roundup(kva_hi - kva_lo + L2_SIZE, L2_SIZE);
	kpages = (kspan + L2_SIZE) / PAGE_SIZE;	/* extra 2M for alignment */
	st = BS->AllocatePages(AllocateAnyPages, EfiLoaderCode, kpages,
	    &kpa_raw);
	if (EFI_ERROR(st))
		fail("AllocatePages(kernel)", st);
	kpa = roundup(kpa_raw, L2_SIZE);
	memset((void *)kpa, 0, kspan);
	for (i = 0; i < eh->e_phnum; i++) {
		if (ph[i].p_type != PT_LOAD)
			continue;
		memcpy((void *)(kpa + ph[i].p_vaddr - KERNBASE),
		    kernel_elf + ph[i].p_offset, ph[i].p_filesz);
	}

	/* page table pool: 4 MiB */
	st = BS->AllocatePages(AllocateAnyPages, EfiLoaderData, 1024, &pt_pool);
	if (EFI_ERROR(st))
		fail("AllocatePages(pt)", st);
	pt_next = pt_pool;
	pt_pool_end = pt_pool + 1024 * PAGE_SIZE;

	st = BS->AllocatePages(AllocateAnyPages, EfiLoaderData,
	    howmany(sizeof(*bi), PAGE_SIZE), &bi_pa);
	if (EFI_ERROR(st))
		fail("AllocatePages(bootinfo)", st);
	bi = (struct bootinfo *)bi_pa;
	memset(bi, 0, sizeof(*bi));
	bi->bi_magic = BOOTINFO_MAGIC;
	bi->bi_version = BOOTINFO_VERSION;
	bi->bi_kern_pa = kpa;
	bi->bi_kern_size = kspan;
	bi->bi_efi_systab = (uint64_t)systab;
	bi->bi_entry_el = el;

	/* command line: UCS-2 LoadOptions from systemd-boot */
	if (BS->HandleProtocol(image, &lip_guid, (void **)&li) == EFI_SUCCESS &&
	    li->LoadOptions != NULL) {
		CHAR16 *o = li->LoadOptions;
		size_t n = li->LoadOptionsSize / 2, j = 0;
		for (size_t k = 0; k < n && o[k] && j < BI_CMDLINE - 1; k++)
			bi->bi_cmdline[j++] = o[k] < 0x80 ? (char)o[k] : '?';
		bi->bi_cmdline[j] = 0;
	}

	/* no options from a boot manager: \cmdline.txt on the ESP */
	if (bi->bi_cmdline[0] == 0) {
		char cb[BI_CMDLINE];
		long n = esp_read(image, (CHAR16 *)L"\\cmdline.txt", cb,
		    sizeof(cb) - 1);
		for (long i = 0; i < n; i++)
			bi->bi_cmdline[i] = (cb[i] == '\n' || cb[i] == '\r') ?
			    ' ' : cb[i];
		if (n > 0)
			bi->bi_cmdline[n] = 0;
	}
	if (has_word(bi->bi_cmdline, "oneshot"))
		oneshot_restore(image);

	/* device tree: copy it next to bootinfo so it survives */
	for (UINTN t = 0; t < systab->NumberOfTableEntries; t++) {
		EFI_CONFIGURATION_TABLE *ct = &systab->ConfigurationTable[t];
		if (guid_eq(&ct->VendorGuid, &fdt_guid)) {
			const uint8_t *f = ct->VendorTable;
			uint32_t sz = (uint32_t)f[4] << 24 | f[5] << 16 |
			    f[6] << 8 | f[7];
			uint64_t fpa;
			st = BS->AllocatePages(AllocateAnyPages, EfiLoaderData,
			    howmany(sz, PAGE_SIZE), &fpa);
			if (EFI_ERROR(st))
				fail("AllocatePages(fdt)", st);
			memcpy((void *)fpa, f, sz);
			bi->bi_fdt_pa = fpa;
			bi->bi_fdt_size = sz;
		}
	}
	if (bi->bi_fdt_pa == 0)
		puts16("efiboot: warning: no device tree from firmware\n");

	puts16("efiboot: kernel alloc ");
	puthex(kpa_raw);
	puts16(" span ");
	puthex(kspan);
	puts16(" fdt copy ");
	puthex(bi->bi_fdt_pa);
	puts16(" bootinfo ");
	puthex(bi_pa);
	puts16(" image ");
	puthex((uint64_t)kernel_elf);
	puts16("\n");
	puts16("efiboot: kernel at ");
	puthex(kpa);
	puts16(" EL");
	puthex(el);
	puts16("\n");
	log_flush();

	/* memory map: size it, allocate with headroom, then ExitBootServices */
	map_size = 0;
	BS->GetMemoryMap(&map_size, NULL, &map_key, &desc_size, &desc_ver);
	map_size += 16 * desc_size;
	if (BS->AllocatePool(EfiLoaderData, map_size, (void **)&mmap))
		fail("AllocatePool(mmap)", 0);

	ttbr1 = pt_alloc();
	ttbr0 = pt_alloc();

	for (int tries = 0;; tries++) {
		UINTN sz = map_size;
		st = BS->GetMemoryMap(&sz, mmap, &map_key, &desc_size,
		    &desc_ver);
		if (EFI_ERROR(st))
			fail("GetMemoryMap", st);

		/*
		 * Build the bootinfo memory list and the DMAP.  This must not
		 * call boot services (it would change map_key), so only the
		 * preallocated pool is used.
		 */
		bi->bi_nmem = 0;
		for (UINTN off = 0; off < sz; off += desc_size) {
			EFI_MEMORY_DESCRIPTOR *d = (void *)((uint8_t *)mmap +
			    off);
			uint64_t s = d->PhysicalStart;
			uint64_t len = d->NumberOfPages * PAGE_SIZE;
			uint32_t type;

			if (!is_ram(d->Type))
				continue;
			switch (d->Type) {
			case EfiConventionalMemory:
			case EfiBootServicesCode:
			case EfiBootServicesData:
			case EfiLoaderCode:
				type = BI_MEM_FREE;
				break;
			case EfiLoaderData:
				/* ours: kernel, tables, bootinfo, fdt */
				type = BI_MEM_KERNEL;
				break;
			default:
				type = BI_MEM_RESERVED;
			}
			if (bi->bi_nmem < BI_MAXMEM) {
				struct bi_mem *m = &bi->bi_mem[bi->bi_nmem];
				if (bi->bi_nmem > 0 && m[-1].type == type &&
				    m[-1].start + m[-1].size == s) {
					m[-1].size += len;
				} else {
					m->start = s;
					m->size = len;
					m->type = type;
					bi->bi_nmem++;
				}
			}
			if (s + len <= DMAP_SIZE)
				map_range(ttbr1, PHYS_TO_DMAP(s), s, len,
				    ATTR_AF | ATTR_SH_IS | ATTR_IDX(MAIR_IDX_WB)
				    | ATTR_AP_KRW | ATTR_UXN);
		}

		/* kernel image: RWX for now, tightened by pmap_bootstrap */
		map_range(ttbr1, KERNBASE, kpa, kspan, ATTR_AF | ATTR_SH_IS |
		    ATTR_IDX(MAIR_IDX_WB) | ATTR_AP_KRW | ATTR_UXN);
		/* identity map of the image for the MMU switch */
		map_range(ttbr0, kpa, kpa, kspan, ATTR_AF | ATTR_SH_IS |
		    ATTR_IDX(MAIR_IDX_WB) | ATTR_AP_KRW | ATTR_UXN);

		st = BS->ExitBootServices(image, map_key);
		if (st == EFI_SUCCESS)
			break;
		if (tries > 4)
			fail("ExitBootServices", st);
		/* map changed under us: tables are idempotent, retry */
	}

	/* No boot services from here on.  ConOut is gone too. */
	bi->bi_ttbr1 = (uint64_t)ttbr1;
	bi->bi_ttbr0 = (uint64_t)ttbr0;
	bi->bi_ptpool_pa = pt_next;
	bi->bi_ptpool_npages = (pt_pool_end - pt_next) / PAGE_SIZE;

	dcache_clean_range(kpa, kspan);
	dcache_clean_range(pt_pool, pt_pool_end - pt_pool);
	dcache_clean_range(bi_pa, sizeof(*bi));
	if (bi->bi_fdt_pa)
		dcache_clean_range(bi->bi_fdt_pa, bi->bi_fdt_size);
	__asm volatile("ic iallu; dsb sy; isb" ::: "memory");

	((kentry_t)(kpa + eh->e_entry - KERNBASE))(bi_pa);
	for (;;)
		;
}
