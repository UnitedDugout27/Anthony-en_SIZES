/*
 * ps3mca-tool - PlayStation 3 Memory Card Adaptor Software
 * Copyright (C) 2011 - jimmikaelkael <jimmikaelkael@wanadoo.fr>
 * Copyright (C) 2011 - "someone who wants to stay anonymous"
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "stdafx.h"
#include "mcio.h"
#include "usbd.h"
#include "mecha_emu.h"
#include "util.h"

#include <stdio.h>
#include <time.h>

 /* Card Flags */
#define CF_USE_ECC			0x01
#define CF_BAD_BLOCK			0x08
#define CF_ERASE_ZEROES			0x10

#include <vector>
#include <algorithm>

/* ===================================================================
 * Staging: run card operations against a copy of the card held in
 * memory, then write each changed block to the real card once.
 *
 * Sony's file system code flushes everything after every small step,
 * and protects each flush by copying the block to a backup block first.
 * Copying many saves that way rewrites the same few blocks thousands of
 * times. Running it against memory instead, and writing only the final
 * result, is far faster and wears the card far less. Blocks are read
 * from the real card only when Sony's code first looks at them.
 * =================================================================== */
struct McStage {
	int pagesize, ppb, pages, flags, stride, spare, blocks;
	std::vector< std::vector<uint8_t> > cur, orig;	/* per block: pages * (data + spare) */
	std::vector<uint8_t> loaded, known, dirty;
	int error;
};
static McStage *mcio_stage = NULL;
static int mcio_stage_active = 0;
static uint8_t stg_frame[1024];	/* the emulated adapter's reply */
static uint8_t stg_wbuf[2048];
static int stg_mode = 0, stg_page = 0, stg_cursor = 0;
static uint8_t stg_io[1024];	/* own buffer for real reads, so a staged command in flight is not disturbed */

static uint8_t stg_edc(const uint8_t *b, int n)
{
	uint8_t c = 0;
	for (int i = 0; i < n; i++)
		c ^= b[i];
	return c;
}

/* read one page (and its spare area) straight from the real card */
static int stg_real_read_page(int page, uint8_t *data, uint8_t *spare)
{
	McStage *st = mcio_stage;
	struct usbio_data *io = (struct usbio_data *)stg_io;
	int chunks = st->pagesize >> 7;

	for (int tries = 0; tries < 5; tries++) {
		int ok = 1;
		memset(io->mc_data, 0, 9);
		io->mc_data[0] = 0x81;
		io->mc_data[1] = 0x23;
		append_le_uint32(&io->mc_data[2], page);
		io->mc_data[6] = stg_edc(&io->mc_data[2], 4);
		io->mc_data_len = 9;
		append_le_uint16((uint8_t *)&io->dev_data, 0x42aa);
		usbd_bulk_write(stg_io, io->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read(stg_io, sizeof(stg_io));
		if (read_le_uint16((uint8_t *)&io->dev_data) != 0x5a55 || io->mc_data[8] != 0x5a)
			continue;

		for (int i = 0; ok && i < chunks + ((st->flags & CF_USE_ECC) ? 1 : 0); i++) {
			int n = (i < chunks) ? 128 : st->spare;
			memset(io->mc_data, 0, n + 6);
			io->mc_data[0] = 0x81;
			io->mc_data[1] = 0x43;
			io->mc_data[2] = (uint8_t)n;
			io->mc_data_len = (uint8_t)(n + 6);
			append_le_uint16((uint8_t *)&io->dev_data, 0x42aa);
			usbd_bulk_write(stg_io, io->mc_data_len + USBIO_DATA_HDRLEN);
			usbd_bulk_read(stg_io, sizeof(stg_io));
			if (read_le_uint16((uint8_t *)&io->dev_data) != 0x5a55 || io->mc_data[n + 5] != 0x5a
				|| stg_edc(&io->mc_data[4], n) != io->mc_data[n + 4])
				ok = 0;
			else if (i < chunks)
				memcpy(data + i * 128, &io->mc_data[4], 128);
			else
				memcpy(spare, &io->mc_data[4], n);
		}

		memset(io->mc_data, 0, 4);
		io->mc_data[0] = 0x81;
		io->mc_data[1] = 0x81;
		io->mc_data_len = 4;
		append_le_uint16((uint8_t *)&io->dev_data, 0x42aa);
		usbd_bulk_write(stg_io, io->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read(stg_io, sizeof(stg_io));
		if (read_le_uint16((uint8_t *)&io->dev_data) != 0x5a55 || io->mc_data[3] != 0x5a)
			ok = 0;
		if (ok)
			return 0;
	}
	return -1;
}

/* bring a block of the real card into memory the first time it is needed */
static void stg_load(int blk)
{
	McStage *st = mcio_stage;
	if (blk < 0 || blk >= st->blocks || st->loaded[blk])
		return;
	st->cur[blk].assign((size_t)st->ppb * st->stride, (st->flags & CF_ERASE_ZEROES) ? 0x00 : 0xFF);
	for (int p = 0; p < st->ppb; p++) {
		uint8_t *pg = &st->cur[blk][(size_t)p * st->stride];
		if (stg_real_read_page(blk * st->ppb + p, pg, pg + st->pagesize) != 0)
			st->error = 1;	/* can't trust this copy; nothing will be written */
	}
	st->orig[blk] = st->cur[blk];
	st->loaded[blk] = 1;
	st->known[blk] = 1;
}

/* the emulated adapter: same protocol as the real one */
static void stg_handle(uint8_t *buf, int bsize)
{
	McStage *st = mcio_stage;
	struct usbio_data *in = (struct usbio_data *)buf;
	uint8_t *d = in->mc_data;
	struct usbio_data *out = (struct usbio_data *)stg_frame;
	uint8_t cmd = d[1];
	int blk;

	memset(stg_frame, 0x5a, sizeof(stg_frame));
	memcpy(out->mc_data, d, 3);
	switch (cmd) {
	case 0x21:	/* erase address */
	case 0x22:	/* write address */
	case 0x23:	/* read address */
		stg_page = (int)read_le_uint32(&d[2]);
		stg_mode = (cmd == 0x22) ? 1 : (cmd == 0x23) ? 2 : 0;
		stg_cursor = 0;
		break;
	case 0x82:	/* erase the block */
		blk = stg_page / st->ppb;
		if (blk >= 0 && blk < st->blocks) {
			st->cur[blk].assign((size_t)st->ppb * st->stride, (st->flags & CF_ERASE_ZEROES) ? 0x00 : 0xFF);
			st->loaded[blk] = 1;
			st->dirty[blk] = 1;
		}
		break;
	case 0x42:	/* data to write */
		if (stg_cursor + d[2] <= (int)sizeof(stg_wbuf)) {
			memcpy(stg_wbuf + stg_cursor, d + 3, d[2]);
			stg_cursor += d[2];
		}
		break;
	case 0x43: {	/* data to read */
		int n = d[2];
		blk = stg_page / st->ppb;
		if (blk >= 0 && blk < st->blocks && stg_cursor + n <= st->stride) {
			stg_load(blk);
			memcpy(&out->mc_data[4], &st->cur[blk][(size_t)(stg_page % st->ppb) * st->stride + stg_cursor], n);
		}
		out->mc_data[4 + n] = stg_edc(&out->mc_data[4], n);
		stg_cursor += n;
		break; }
	case 0x81:	/* end of a read or write */
		blk = stg_page / st->ppb;
		if (stg_mode == 1 && blk >= 0 && blk < st->blocks) {
			stg_load(blk);
			uint8_t *pg = &st->cur[blk][(size_t)(stg_page % st->ppb) * st->stride];
			for (int i = 0; i < stg_cursor && i < st->stride; i++)
				pg[i] &= stg_wbuf[i];	/* flash: writing can only clear bits */
			st->dirty[blk] = 1;
		}
		stg_mode = 0;
		break;
	case 0x26:	/* card specs */
		out->mc_data[2] = (uint8_t)st->flags;
		append_le_uint16(&out->mc_data[3], (uint16_t)st->pagesize);
		append_le_uint16(&out->mc_data[5], (uint16_t)st->ppb);
		append_le_uint32(&out->mc_data[7], (uint32_t)st->pages);
		out->mc_data[11] = stg_edc(&out->mc_data[3], 8);
		out->mc_data[12] = 0x5a;
		break;
	default:	/* handshake and status commands: plain acknowledgement */
		break;
	}
	(void)bsize;
}

static int mcio_bulk_write(uint8_t *buf, int bsize)
{
	if (!mcio_stage_active)
		return usbd_bulk_write(buf, bsize);
	stg_handle(buf, bsize);
	return bsize;
}

static int mcio_bulk_read(uint8_t *buf, int bsize)
{
	if (!mcio_stage_active)
		return usbd_bulk_read(buf, bsize);
	/* reply: status, then the data. The two header bytes in between (length and
	 * padding) are left as they are: the real adapter rejects requests whose
	 * padding byte isn't 0, and this buffer is reused for the next request. */
	append_le_uint16(buf, 0x5a55);
	if (bsize > USBIO_DATA_HDRLEN)
		memcpy(buf + USBIO_DATA_HDRLEN, stg_frame + USBIO_DATA_HDRLEN,
			(bsize < (int)sizeof(stg_frame) ? bsize : (int)sizeof(stg_frame)) - USBIO_DATA_HDRLEN);
	return bsize;
}

/* everything below talks to the card through the functions above */
#define usbd_bulk_write mcio_bulk_write
#define usbd_bulk_read mcio_bulk_read


#define MCIO_CLUSTERSIZE		1024
#define MCIO_CLUSTERFATENTRIES		256

/* Memory Card device types */
#define sceMcTypeNoCard			0
#define sceMcTypePS1			1
#define sceMcTypePS2			2
#define sceMcTypePDA			3


static uint8_t usbio_buf[1024];
static struct usbio_data *iodata = (struct usbio_data *)usbio_buf;

char SUPERBLOCK_MAGIC[] = "Sony PS2 Memory Card Format ";
char SUPERBLOCK_VERSION[] = "1.2.0.0";

#pragma pack(1)
struct MCDevInfo {			/* size = 384 */
	uint8_t  magic[28];		/* Superblock magic, on PS2 MC : "Sony PS2 Memory Card Format " */
	uint8_t  version[12];		/* Version number of the format used, 1.2 indicates full support for bad_block_list */
	uint16_t pagesize;		/* size in bytes of a memory card page */
	uint16_t pages_per_cluster;	/* number of pages in a cluster */
	uint16_t blocksize;		/* number of pages in an erase block */
	uint16_t unused;		/* unused */
	uint32_t clusters_per_card;	/* total size in clusters of the memory card */
	uint32_t alloc_offset;		/* Cluster offset of the first allocatable cluster. Cluster values in the FAT and directory entries */
					/* are relative to this. This is the cluster immediately after the FAT */
	uint32_t alloc_end;		/* The cluster after the highest allocatable cluster. Relative to alloc_offset. Not used */
	uint32_t rootdir_cluster;	/* First cluster of the root directory. Relative to alloc_offset. Must be zero */
	uint32_t backup_block1;		/* Erase block used as a backup area during programming. Normally the the last block on the card, */
					/* it may have a different value if that block was found to be bad */
	uint32_t backup_block2;		/* This block should be erased to all ones. Normally the the second last block on the card */
	uint8_t  unused2[8];
	uint32_t ifc_list[32];		/* List of indirect FAT clusters. On a standard 8M card there's only one indirect FAT cluster */
	uint32_t bad_block_list[32];	/* List of erase blocks that have errors and shouldn't be used */
	uint8_t  cardtype;		/* Memory card type. Must be 2, indicating that this is a PS2 memory card */
	uint8_t  cardflags;		/* Physical characteristics of the memory card */
	uint16_t unused3;
	uint32_t cluster_size;
	uint32_t FATentries_per_cluster;
	uint32_t clusters_per_block;
	uint32_t cardform;
	uint32_t rootdir_cluster2;
	uint32_t unknown1;
	uint32_t unknown2;
	uint32_t max_allocatable_clusters;
	uint32_t unknown3;
	uint32_t unknown4;
	uint32_t unknown5;
}/* __attribute__((packed))*/;

struct MCDevInfo mcio_devinfo;

struct MCCacheEntry {
	int32_t   cluster;
	uint8_t  *cl_data;
	uint8_t   wr_flag;
	uint8_t   rd_flag;
} /*__attribute__((packed))*/;

struct MCCacheDir {
	int32_t   cluster;
	int32_t   fsindex;
	int32_t   maxent;
	uint32_t  unused;
}/* __attribute__((packed))*/;

struct MCFatCluster {
	int32_t entry[MCIO_CLUSTERFATENTRIES];
}/* __attribute__((packed))*/;
#pragma pack()

#define MAX_CACHEENTRY		36
uint8_t mcio_cachebuf[MAX_CACHEENTRY * MCIO_CLUSTERSIZE];
struct MCCacheEntry mcio_entrycache[MAX_CACHEENTRY];
struct MCCacheEntry *mcio_mccache[MAX_CACHEENTRY];

struct MCCacheEntry *pmcio_entrycache;
struct MCCacheEntry **pmcio_mccache;

#pragma pack(1)
struct MCFatCache {
	int32_t entry[(MCIO_CLUSTERFATENTRIES * 2) + 1];
}/* __attribute__((packed))*/;

struct MCFatCache mcio_fatcache;

struct MCFsEntry { /* size = 512 */
	uint16_t mode;
	uint16_t unused;
	uint32_t length;
	struct sceMcStDateTime created;
	uint32_t cluster;
	uint32_t dir_entry;
	struct sceMcStDateTime modified;
	uint32_t attr;
	uint32_t unused2[7];
	char     name[32];
	uint8_t  unused3[416];
}/* __attribute__((packed))*/;
#pragma pack()

#define MAX_CACHEDIRENTRY	3
struct MCFsEntry mcio_dircache[MAX_CACHEDIRENTRY];


uint8_t mcio_pagebuf[1056];
uint8_t *mcio_pagedata[32];
uint8_t mcio_eccdata[512]; /* size for 32 ecc */

uint8_t mcio_backupbuf[16384];

int32_t mcio_badblock = 0;
int32_t mcio_replacementcluster[16];

uint8_t mcio_xortable[256] = {
	0x00, 0x87, 0x96, 0x11, 0xA5, 0x22, 0x33, 0xB4,
	0xB4, 0x33, 0x22, 0xA5, 0x11, 0x96, 0x87, 0x00,
	0xC3, 0x44, 0x55, 0xD2, 0x66, 0xE1, 0xF0, 0x77,
	0x77, 0xF0, 0xE1, 0x66, 0xD2, 0x55, 0x44, 0xC3,
	0xD2, 0x55, 0x44, 0xC3, 0x77, 0xF0, 0xE1, 0x66,
	0x66, 0xE1, 0xF0, 0x77, 0xC3, 0x44, 0x55, 0xD2,
	0x11, 0x96, 0x87, 0x00, 0xB4, 0x33, 0x22, 0xA5,
	0xA5, 0x22, 0x33, 0xB4, 0x00, 0x87, 0x96, 0x11,
	0xE1, 0x66, 0x77, 0xF0, 0x44, 0xC3, 0xD2, 0x55,
	0x55, 0xD2, 0xC3, 0x44, 0xF0, 0x77, 0x66, 0xE1,
	0x22, 0xA5, 0xB4, 0x33, 0x87, 0x00, 0x11, 0x96,
	0x96, 0x11, 0x00, 0x87, 0x33, 0xB4, 0xA5, 0x22,
	0x33, 0xB4, 0xA5, 0x22, 0x96, 0x11, 0x00, 0x87,
	0x87, 0x00, 0x11, 0x96, 0x22, 0xA5, 0xB4, 0x33,
	0xF0, 0x77, 0x66, 0xE1, 0x55, 0xD2, 0xC3, 0x44,
	0x44, 0xC3, 0xD2, 0x55, 0xE1, 0x66, 0x77, 0xF0,
	0xF0, 0x77, 0x66, 0xE1, 0x55, 0xD2, 0xC3, 0x44,
	0x44, 0xC3, 0xD2, 0x55, 0xE1, 0x66, 0x77, 0xF0,
	0x33, 0xB4, 0xA5, 0x22, 0x96, 0x11, 0x00, 0x87,
	0x87, 0x00, 0x11, 0x96, 0x22, 0xA5, 0xB4, 0x33,
	0x22, 0xA5, 0xB4, 0x33, 0x87, 0x00, 0x11, 0x96,
	0x96, 0x11, 0x00, 0x87, 0x33, 0xB4, 0xA5, 0x22,
	0xE1, 0x66, 0x77, 0xF0, 0x44, 0xC3, 0xD2, 0x55,
	0x55, 0xD2, 0xC3, 0x44, 0xF0, 0x77, 0x66, 0xE1,
	0x11, 0x96, 0x87, 0x00, 0xB4, 0x33, 0x22, 0xA5,
	0xA5, 0x22, 0x33, 0xB4, 0x00, 0x87, 0x96, 0x11,
	0xD2, 0x55, 0x44, 0xC3, 0x77, 0xF0, 0xE1, 0x66,
	0x66, 0xE1, 0xF0, 0x77, 0xC3, 0x44, 0x55, 0xD2,
	0xC3, 0x44, 0x55, 0xD2, 0x66, 0xE1, 0xF0, 0x77,
	0x77, 0xF0, 0xE1, 0x66, 0xD2, 0x55, 0x44, 0xC3,
	0x00, 0x87, 0x96, 0x11, 0xA5, 0x22, 0x33, 0xB4,
	0xB4, 0x33, 0x22, 0xA5, 0x11, 0x96, 0x87, 0x00
};


struct MCFHandle { /* size = 48 */
	uint8_t  status;
	uint8_t  wrflag;
	uint8_t  rdflag;
	uint8_t  unknown1;
	uint8_t  drdflag;
	uint8_t  unknown2;
	uint16_t unknown3;
	uint32_t position;
	uint32_t filesize;
	uint32_t freeclink;
	uint32_t clink;
	uint32_t clust_offset;
	uint32_t cluster;
	uint32_t fsindex;
	uint32_t parent_cluster;
	uint32_t parent_fsindex;
};

#define MAX_FDHANDLES	3
struct MCFHandle mcio_fdhandles[MAX_FDHANDLES];

struct sceMcStDateTime mcio_fsmodtime;

static int Card_FileClose(int fd);


static void long_multiply(uint32_t v1, uint32_t v2, uint32_t *HI, uint32_t *LO)
{
	register uint32_t a, b, c, d;
	register uint32_t x, y;

	a = (v1 >> 16) & 0xffff;
	b = v1 & 0xffff;
	c = (v2 >> 16) & 0xffff;
	d = v2 & 0xffff;

	*LO = b * d;
	x = a * d + c * b;
	y = ((*LO >> 16) & 0xffff) + x;

	*LO = (*LO & 0xffff) | ((y & 0xffff) << 16);
	*HI = (y >> 16) & 0xffff;

	*HI += a * c;
}

static uint8_t calcEDC(uint8_t *buf, int size)
{
	uint8_t checksum = 0;
	int i;

	for (i = 0; i < size; i++)
		checksum ^= buf[i];

	return checksum;
}

static void Card_DataChecksum(uint8_t *pagebuf, uint8_t *ecc)
{
	register uint8_t *p, *p_ecc;
	register int32_t i, a2, a3, v, t0;

	p = pagebuf;
	a2 = 0;
	a3 = 0;
	t0 = 0;

	for (i = 0; i < 128; i++) {
		v = mcio_xortable[*p++];
		a2 ^= v;
		if (v & 0x80) {
			a3 ^= ~i;
			t0 ^= i;
		}
	}

	p_ecc = ecc;
	p_ecc[0] = ~a2 & 0x77;
	p_ecc[1] = ~a3 & 0x7F;
	p_ecc[2] = ~t0 & 0x7F;
}

static int Card_CorrectData(uint8_t *pagebuf, uint8_t *ecc)
{
	register int32_t xor0, xor1, xor2, xor3, xor4;
	uint8_t eccbuf[12];

	Card_DataChecksum(pagebuf, eccbuf);

	xor0 = ecc[0] ^ eccbuf[0];
	xor1 = ecc[1] ^ eccbuf[1];
	xor2 = ecc[2] ^ eccbuf[2];

	xor3 = xor1 ^ xor2;
	xor4 = (xor0 & 0xf) ^ (xor0 >> 4);

	if (!xor0 && !xor1 && !xor2)
		return 0;

	if ((xor3 == 0x7f) && (xor4 == 0x7)) {
		ecc[xor2] ^= 1 << (xor0 >> 4);
		return -1;
	}

	xor0 = 0;
	for (xor2 = 7; xor2 >= 0; xor2--) {
		if ((xor3 & 1))
			xor0++;
		xor3 = xor3 >> 1;
	}

	for (xor2 = 3; xor2 >= 0; xor2--) {
		if ((xor4 & 1))
			xor0++;
		xor4 = xor4 >> 1;
	}

	if (xor0 == 1)
		return -2;

	return -3;
}

static int mcio_chrpos(char *str, char chr)
{
	char *p;

	p = str;
	for (p = str; *p != 0; p++) {
		if (*p == (chr & 0xff))
			break;
	}

	if (*p != (chr & 0xff))
		return -1;

	return p - str;
}

void mcio_getmcrtime(struct sceMcStDateTime *mc_time)
{
	time_t rawtime;
	struct tm tmv;	/* was a null pointer, which crashed when a folder was created */
	struct tm *ptm = &tmv;

	time(&rawtime);
	gmtime_s(ptm, &rawtime);

	mc_time->Resv2 = 0;
	mc_time->Sec = ptm->tm_sec;
	mc_time->Min = ptm->tm_min;
	mc_time->Hour = ptm->tm_hour;
	mc_time->Day = ptm->tm_mday;
	mc_time->Month = ptm->tm_mon + 1;
	append_le_uint16((uint8_t *)&mc_time->Year, ptm->tm_year + 1900);
}

static int CardAuth_Cmd(uint8_t cmd, uint8_t subcmd)
{
	memset((void *)&iodata->mc_data, 0, 5);
	iodata->mc_data[0] = 0x81;
	iodata->mc_data[1] = cmd;
	iodata->mc_data[2] = subcmd;
	iodata->mc_data_len = 5;
	append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
	usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
	usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
	if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
		return sceMcResFailAuth;

	return sceMcResSucceed;
}

static int CardAuth_Cmd_Read(uint8_t cmd, uint8_t subcmd, uint8_t *data)
{
	memset((void *)&iodata->mc_data, 0, 14);
	iodata->mc_data[0] = 0x81;
	iodata->mc_data[1] = cmd;
	iodata->mc_data[2] = subcmd;
	iodata->mc_data_len = 14;
	append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
	usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
	usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
	if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
		return sceMcResFailAuth;
	memrcpy(data, &iodata->mc_data[4], 8);

	return sceMcResSucceed;
}

static int CardAuth_Cmd_Write(uint8_t cmd, uint8_t subcmd, uint8_t *data)
{
	memset((void *)&iodata->mc_data, 0, 14);
	memrcpy(&iodata->mc_data[3], data, 8);
	iodata->mc_data[11] = calcEDC(&iodata->mc_data[3], 8);
	iodata->mc_data[0] = 0x81;
	iodata->mc_data[1] = cmd;
	iodata->mc_data[2] = subcmd;
	iodata->mc_data_len = 14;
	append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
	usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
	usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
	if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
		return sceMcResFailAuth;

	return sceMcResSucceed;
}

static int CardAuth_Reset(void)
{
	int retries = 0;

	while (retries++ < 5) {
		if (CardAuth_Cmd(0xf3, 0x00) == 0)
			break;
	}

	if (retries >= 5)
		return sceMcResFailResetAuth;

	return sceMcResSucceed;
}

static int Card_Changed(void)
{
	int retries = 0;

	while (retries++ < 5) {

		memset((void *)&iodata->mc_data, 0, 4);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x11;
		iodata->mc_data_len = 4;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[3] != 0x66)
			break;
	}

	if (retries >= 5)
		return sceMcResChangedCard;

	return sceMcResSucceed;
}

static int Card_Validate(void)
{
	int retries = 0;

	while (retries++ < 5) {

		memset((void *)&iodata->mc_data, 0, 5);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x28;
		iodata->mc_data_len = 5;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[4] != 0x66)
			break;
	}

	if (retries >= 5)
		return sceMcResFailDetect;

	return sceMcResSucceed;
}

static int Card_SetTerminationCode(void)
{
	int retries = 0;

	while (retries++ < 5) {

		memset((void *)&iodata->mc_data, 0, 5);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x27;
		iodata->mc_data[2] = 0x5a;
		iodata->mc_data_len = 5;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[4] == 0x5a)
			break;
	}

	if (retries >= 5)
		return sceMcResFailDetect2;

	return sceMcResSucceed;
}

static int Card_GetSpecs(uint16_t *pagesize, uint16_t *blocksize, int32_t *cardsize, uint8_t *flags)
{
	int retries = 0;

	while (retries++ < 5) {

		memset((void *)&iodata->mc_data, 0, 13);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x26;
		iodata->mc_data[2] = 0x5a;
		iodata->mc_data_len = 13;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[12] == 0x5a) {
			/* checking EDC */
			uint8_t r = calcEDC(&iodata->mc_data[3], 8);
			if (r == iodata->mc_data[11])
				break;
		}
	}

	if (retries >= 5)
		return sceMcResChangedCard;

	*flags = iodata->mc_data[2];
	*pagesize = read_le_uint16(&iodata->mc_data[3]);
	*blocksize = read_le_uint16(&iodata->mc_data[5]);
	*cardsize = read_le_uint32(&iodata->mc_data[7]);

	return sceMcResSucceed;
}

static int Card_EraseBlock(int32_t block, uint8_t **pagebuf, uint8_t *eccbuf)
{
	register int retries = 0;
	int32_t size, ecc_offset, page;
	uint8_t *p_ecc;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);

	page = block * blocksize;

	while (retries++ < 5) {

		memset((void *)&iodata->mc_data, 0, 9);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x21;
		iodata->mc_data_len = 9;
		append_le_uint32((uint8_t *)&iodata->mc_data[2], page);
		iodata->mc_data[6] = calcEDC((uint8_t *)&iodata->mc_data[2], 4);
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[8] != 0x5a)
			continue;

		memset((void *)&iodata->mc_data, 0, 4);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x82;
		iodata->mc_data_len = 4;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[3] != 0x5a)
			continue;

		break;
	}

	if (retries >= 5)
		return sceMcResChangedCard;

	if (pagebuf && eccbuf) { /* This part leave the first ecc byte of each block page in eccbuf */
		memset(eccbuf, 0, 32);

		page = 0;
		uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);

		while (page < blocksize) {
			ecc_offset = page * pagesize;
			if (ecc_offset < 0)
				ecc_offset += 0x1f;
			ecc_offset = ecc_offset >> 5;
			p_ecc = (uint8_t *)(eccbuf + ecc_offset);
			size = 0;
			while (size < pagesize) {
				if (*pagebuf)
					Card_DataChecksum((uint8_t *)(*pagebuf + size), p_ecc);
				size += 128;
				p_ecc += 3;
			}
			pagebuf++;
			page++;
		}
	}

	retries = 0;
	while (retries++ < 100) {

		memset((void *)&iodata->mc_data, 0, 4);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x12;
		iodata->mc_data_len = 4;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[3] == 0x5a)
			return sceMcResSucceed;
	}

	if (iodata->mc_data[3] == 0x66)
		return sceMcResFailReplace;

	return sceMcResNoFormat;
}

static int Card_WritePageData(int32_t page, uint8_t *pagebuf, uint8_t *eccbuf)
{
	int i, retries = 0;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	int count = pagesize >> 7;

	while (retries++ < 5) {

		memset((void *)&iodata->mc_data, 0, 9);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x22;
		append_le_uint32((uint8_t *)&iodata->mc_data[2], page);
		iodata->mc_data[6] = calcEDC((uint8_t *)&iodata->mc_data[2], 4);
		iodata->mc_data_len = 9;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[8] != 0x5a)
			continue;

		for (i = 0; i < count; i++) {
			memset((void *)&iodata->mc_data, 0, 134);
			iodata->mc_data[0] = 0x81;
			iodata->mc_data[1] = 0x42;
			iodata->mc_data[2] = 128;
			iodata->mc_data_len = 134;
			memcpy(&iodata->mc_data[3], &pagebuf[i << 7], 128);
			iodata->mc_data[131] = calcEDC((uint8_t *)&iodata->mc_data[3], 128);
			append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
			usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
			usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
			if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
				continue;

			if (iodata->mc_data[129] != 0x5a)
				continue;
		}

		if (mcdi->cardflags & CF_USE_ECC) {
			int32_t sparesize = pagesize >> 5;

			memset((void *)&iodata->mc_data, 0, sparesize + 6);
			iodata->mc_data[0] = 0x81;
			iodata->mc_data[1] = 0x42;
			iodata->mc_data[2] = (uint8_t)sparesize;
			iodata->mc_data_len = sparesize + 6;
			memcpy(&iodata->mc_data[3], eccbuf, sparesize);
			iodata->mc_data[sparesize + 3] = calcEDC((uint8_t *)&iodata->mc_data[3], sparesize);
			append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
			usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
			usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
			if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
				continue;

			if (iodata->mc_data[sparesize + 5] != 0x5a)
				continue;
		}

		memset((void *)&iodata->mc_data, 0, 4);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x81;
		iodata->mc_data_len = 4;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[3] != 0x5a)
			continue;

		return sceMcResSucceed;
	}

	if (iodata->mc_data[3] == 0x66)
		return sceMcResFailReplace;

	return sceMcResNoFormat;
}

static int Card_ReadPageData(int32_t page, uint8_t *pagebuf, uint8_t *eccbuf)
{
	int i, retries = 0;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	int count = pagesize >> 7;

	while (retries++ < 5) {

		memset((void *)&iodata->mc_data, 0, 9);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x23;
		append_le_uint32((uint8_t *)&iodata->mc_data[2], page);
		iodata->mc_data[6] = calcEDC((uint8_t *)&iodata->mc_data[2], 4);
		iodata->mc_data_len = 9;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[8] != 0x5a)
			continue;

		for (i = 0; i < count; i++) {
			memset((void *)&iodata->mc_data, 0, 134);
			iodata->mc_data[0] = 0x81;
			iodata->mc_data[1] = 0x43;
			iodata->mc_data[2] = 128;
			iodata->mc_data_len = 134;
			append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
			usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
			usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
			if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
				continue;

			if (iodata->mc_data[133] != 0x5a)
				continue;

			if (calcEDC((uint8_t *)&iodata->mc_data[4], 128) != iodata->mc_data[132])
				continue;

			memcpy(&pagebuf[i << 7], &iodata->mc_data[4], 128);
		}

		if (mcdi->cardflags & CF_USE_ECC) {
			int32_t sparesize = pagesize >> 5;

			memset((void *)&iodata->mc_data, 0, sparesize + 6);
			iodata->mc_data[0] = 0x81;
			iodata->mc_data[1] = 0x43;
			iodata->mc_data[2] = (uint8_t)sparesize;
			iodata->mc_data_len = sparesize + 6;
			append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
			usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
			usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
			if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
				continue;

			if (iodata->mc_data[sparesize + 5] != 0x5a)
				continue;

			if (calcEDC((uint8_t *)&iodata->mc_data[4], sparesize) != iodata->mc_data[sparesize + 6 - 2])
				continue;

			memcpy(eccbuf, &iodata->mc_data[4], sparesize);
		}

		memset((void *)&iodata->mc_data, 0, 4);
		iodata->mc_data[0] = 0x81;
		iodata->mc_data[1] = 0x81;
		iodata->mc_data_len = 4;
		append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
		usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
		usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
		if (read_le_uint16((uint8_t *)&iodata->dev_data) != UINT16_C(0x5a55))
			continue;

		if (iodata->mc_data[3] != 0x5a)
			continue;

		break;
	}

	if (retries >= 5)
		return sceMcResChangedCard;

	return sceMcResSucceed;
}

static int Card_Authentificate(void)
{
	uint8_t CardIV[8], CardMaterial[8], CardNonce[8];
	uint8_t MechaChallenge1[8], MechaChallenge2[8], MechaChallenge3[8];
	uint8_t CardResponse1[8], CardResponse2[8], CardResponse3[8];
	uint8_t MechaNonce[8] = { 0xde, 0xad, 0xc0, 0xde, 0xde, 0xad, 0xc0, 0xde };

	int r, auth_retry_count = 0;

	/* we're doing several auth attempt, as the mcman does...
	 * note that some slow cards (like chinese clones) sometimes
	 * fails on the 1st authentification attempts (due to some
	 * timeouts in auth stuff controlled by the MC it seems)
	 */
	while (auth_retry_count++ < 5) {

		meResetCryptoContext();

		/* auth reset */
		CardAuth_Reset();

		/* auth keys change */
		CardAuth_Cmd(0xf7, 0x01);

		/* auth 0x00 */
		CardAuth_Cmd(0xf0, 0x00);

		/* auth 0x01 */
		CardAuth_Cmd_Read(0xf0, 0x01, CardIV);

		/* auth 0x02 */
		CardAuth_Cmd_Read(0xf0, 0x02, CardMaterial);

		/* get the UniqueKey */
		meCardCalcUniqueKey(CardIV, CardMaterial);

		/* auth 0x03 */
		CardAuth_Cmd(0xf0, 0x03);

		/* auth 0x04 */
		CardAuth_Cmd_Read(0xf0, 0x04, CardNonce);

		/* auth 0x05 */
		CardAuth_Cmd(0xf0, 0x05);

		/* generate the MechaCon challenge */
		meCardGenerateChallenge(CardIV, CardNonce, MechaNonce, MechaChallenge1, MechaChallenge2, MechaChallenge3);

		/* auth 0x06 */
		CardAuth_Cmd_Write(0xf0, 0x06, MechaChallenge3);

		/* auth 0x07 */
		CardAuth_Cmd_Write(0xf0, 0x07, MechaChallenge2);

		/* auth 0x08 */
		CardAuth_Cmd(0xf0, 0x08);

		/* auth 0x09 */
		CardAuth_Cmd(0xf0, 0x09);

		/* auth 0x0a */
		CardAuth_Cmd(0xf0, 0x0a);

		/* auth 0x0b */
		CardAuth_Cmd_Write(0xf0, 0x0b, MechaChallenge1);

		/* auth 0x0c */
		CardAuth_Cmd(0xf0, 0x0c);

		/* auth 0x0d */
		CardAuth_Cmd(0xf0, 0x0d);

		/* auth 0x0e */
		CardAuth_Cmd(0xf0, 0x0e);

		/* auth 0x0f */
		CardAuth_Cmd_Read(0xf0, 0x0f, CardResponse1);

		/* auth 0x10 */
		CardAuth_Cmd(0xf0, 0x10);

		/* auth 0x11 */
		CardAuth_Cmd_Read(0xf0, 0x11, CardResponse2);

		/* auth 0x12 */
		CardAuth_Cmd(0xf0, 0x12);

		/* auth 0x13 */
		CardAuth_Cmd_Read(0xf0, 0x13, CardResponse3);

		/* auth 0x14 */
		CardAuth_Cmd(0xf0, 0x14);

		/* validate the card response */
		r = meCardVerifyResponse(CardResponse1, CardResponse2, CardResponse3);
		if (r == 0)
			break;
	}

	if (r < 0)
		return sceMcResFailAuth;

	return sceMcResSucceed;
}

static int Card_SetDeviceSpecs(void)
{
	int32_t cardsize;
	uint16_t blocksize, pages_per_cluster;
	struct MCDevInfo *mcdi = &mcio_devinfo;

	if (Card_GetSpecs(&mcdi->pagesize, &mcdi->blocksize, &cardsize, &mcdi->cardflags) != sceMcResSucceed)
		return sceMcResFullDevice;

	append_le_uint16((uint8_t *)&mcdi->pages_per_cluster, MCIO_CLUSTERSIZE / read_le_uint16((uint8_t *)&mcdi->pagesize));
	append_le_uint32((uint8_t *)&mcdi->cluster_size, (uint32_t)MCIO_CLUSTERSIZE);
	append_le_uint32((uint8_t *)&mcdi->unknown1, 0);
	append_le_uint32((uint8_t *)&mcdi->unknown2, 0);
	append_le_uint16((uint8_t *)&mcdi->unused, UINT16_C(0xff00));
	append_le_uint32((uint8_t *)&mcdi->FATentries_per_cluster, (uint32_t)MCIO_CLUSTERFATENTRIES);
	append_le_uint32((uint8_t *)&mcdi->unknown5, -1);
	append_le_uint32((uint8_t *)&mcdi->rootdir_cluster2, read_le_uint32((uint8_t *)&mcdi->rootdir_cluster));
	blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);
	pages_per_cluster = read_le_uint16((uint8_t *)&mcdi->pages_per_cluster);
	append_le_uint32((uint8_t *)&mcdi->clusters_per_block, blocksize / pages_per_cluster);
	append_le_uint32((uint8_t *)&mcdi->clusters_per_card, (cardsize / blocksize) * (blocksize / pages_per_cluster));

	return sceMcResSucceed;
}

static int Card_ReadPageWithEcc(int32_t page, uint8_t *pagebuf, uint8_t *eccbuf)
{
	register int r, index, ecres, retries, count, erase_byte;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	//uint8_t eccbuf[32];
	uint8_t *pdata, *peccb;

	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	count = pagesize >> 7;
	erase_byte = (mcdi->cardflags & CF_ERASE_ZEROES) ? 0x00 : 0xFF;

	retries = 0;
	ecres = sceMcResSucceed;
	do {
		if (Card_ReadPageData(page, pagebuf, eccbuf) == sceMcResSucceed) {
			if (mcdi->cardflags & CF_USE_ECC) { /* checking ECC from spare data block */
												/* check for erased page (last byte of spare data set to 0xFF or 0x0) */
				int32_t sparesize = pagesize >> 5;
				if (eccbuf[sparesize - 1] == erase_byte)
					break;

				index = 0;
				peccb = (uint8_t *)eccbuf;
				pdata = (uint8_t *)pagebuf;

				while (index++ < count) {
					r = Card_CorrectData(pdata, peccb);
					if (r < ecres)
						ecres = r;

					peccb += 3;
					pdata += 128;
				};

				if (ecres == sceMcResSucceed)
					break;

				if ((retries == 4) && (!(ecres < -2)))
					break;
			}
		}
	} while (++retries < 5);

	if (retries < 5)
		return sceMcResSucceed;

	return (ecres != sceMcResSucceed) ? sceMcResNoFormat : sceMcResChangedCard;
}

static int Card_ReadPage(int32_t page, uint8_t *pagebuf)
{
	register int r, index, ecres, retries, count, erase_byte;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	uint8_t eccbuf[32];
	uint8_t *pdata, *peccb;

	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	count = pagesize >> 7;
	erase_byte = (mcdi->cardflags & CF_ERASE_ZEROES) ? 0x00 : 0xFF;

	retries = 0;
	ecres = sceMcResSucceed;
	do {
		if (Card_ReadPageData(page, pagebuf, eccbuf) == sceMcResSucceed) {
			if (mcdi->cardflags & CF_USE_ECC) { /* checking ECC from spare data block */
				/* check for erased page (last byte of spare data set to 0xFF or 0x0) */
				int32_t sparesize = pagesize >> 5;
				if (eccbuf[sparesize - 1] == erase_byte)
					break;

				index = 0;
				peccb = (uint8_t *)eccbuf;
				pdata = (uint8_t *)pagebuf;

				while (index++ < count) {
					r = Card_CorrectData(pdata, peccb);
					if (r < ecres)
						ecres = r;

					peccb += 3;
					pdata += 128;
				};

				if (ecres == sceMcResSucceed)
					break;

				if ((retries == 4) && (!(ecres < -2)))
					break;
			}
		}
	} while (++retries < 5);

	if (retries < 5)
		return sceMcResSucceed;

	return (ecres != sceMcResSucceed) ? sceMcResNoFormat : sceMcResChangedCard;
}

static void Card_InitCache(void)
{
	int i, j;
	uint8_t *p;

	j = MAX_CACHEENTRY - 1;
	p = (uint8_t *)mcio_cachebuf;

	for (i = 0; i < MAX_CACHEENTRY; i++) {
		mcio_entrycache[i].cl_data = (uint8_t *)p;
		mcio_mccache[i] = (struct MCCacheEntry *)&mcio_entrycache[j - i];
		mcio_entrycache[i].cluster = -1;
		p += MCIO_CLUSTERSIZE;
	}

	pmcio_entrycache = (struct MCCacheEntry *)mcio_entrycache;
	pmcio_mccache = (struct MCCacheEntry **)mcio_mccache;

	append_le_uint32((uint8_t *)&mcio_devinfo.unknown3, -1);
	append_le_uint32((uint8_t *)&mcio_devinfo.unknown4, -1);
	append_le_uint32((uint8_t *)&mcio_devinfo.unknown5, -1);

	memset((void *)&mcio_fatcache, -1, sizeof(mcio_fatcache));

	append_le_uint32((uint8_t *)&mcio_fatcache.entry[0], 0);
}

static int Card_ClearCache(void)
{
	int i, j;
	struct MCCacheEntry **pmce = (struct MCCacheEntry **)pmcio_mccache;
	struct MCCacheEntry *mce, *mce_save;

	for (i = MAX_CACHEENTRY - 1; i >= 0; i--) {
		mce = (struct MCCacheEntry *)pmce[i];
		if (mce->cluster >= 0) {
			mce->wr_flag = 0;
			mce->cluster = -1;
		}
	}

	for (i = 0; i < (MAX_CACHEENTRY - 1); i++) {
		mce = mce_save = (struct MCCacheEntry *)pmce[i];
		if (mce->cluster < 0) {
			for (j = i + 1; j < MAX_CACHEENTRY; j++) {
				mce = (struct MCCacheEntry *)pmce[j];
				if (mce->cluster >= 0)
					break;
			}
			if (j == MAX_CACHEENTRY)
				break;

			pmce[i] = (struct MCCacheEntry *)pmce[j];
			pmce[j] = (struct MCCacheEntry *)mce_save;
		}
	}

	memset((void *)&mcio_fatcache, -1, sizeof(mcio_fatcache));

	append_le_uint32((uint8_t *)&mcio_fatcache.entry[0], 0);

	return sceMcResSucceed;
}

static struct MCCacheEntry *Card_GetCacheEntry(int32_t cluster)
{
	register int i;
	struct MCCacheEntry *mce = (struct MCCacheEntry *)pmcio_entrycache;

	for (i = 0; i < MAX_CACHEENTRY; i++) {
		if (mce->cluster == cluster)
			return mce;
		mce++;
	}

	return NULL;
}

static void Card_FreeCluster(int32_t cluster) /* release cluster from entrycache */
{
	register int i;
	struct MCCacheEntry *mce = (struct MCCacheEntry *)pmcio_entrycache;

	for (i = 0; i < MAX_CACHEENTRY; i++) {
		if (mce->cluster == cluster) {
			mce->cluster = -1;
			mce->wr_flag = 0;
		}
		mce++;
	}
}

static void Card_AddCacheEntry(struct MCCacheEntry *mce)
{
	register int i;
	struct MCCacheEntry **pmce = (struct MCCacheEntry **)pmcio_mccache;

	for (i = MAX_CACHEENTRY - 1; i >= 0; i--) {
		if (pmce[i] == mce)
			break;
	}

	for (; i != 0; i--) {
		pmce[i] = pmce[i - 1];
	}

	pmce[0] = (struct MCCacheEntry *)mce;
}

static int Card_ReplaceBackupBlock(int32_t block)
{
	register int i;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	if (mcio_badblock > 0)
		return sceMcResFailReplace;

	for (i = 0; i < 16; i++) {
		if (read_le_uint32((uint8_t *)&mcdi->bad_block_list[i]) == -1)
			break;
	}

	uint32_t max_allocatable_clusters = read_le_uint32((uint8_t *)&mcdi->max_allocatable_clusters);

	if (i < 16) {
		uint32_t alloc_offset = read_le_uint32((uint8_t *)&mcdi->alloc_offset);
		uint32_t alloc_end = read_le_uint32((uint8_t *)&mcdi->alloc_end);
		if ((alloc_end - max_allocatable_clusters) < 8)
			return sceMcResFullDevice;

		append_le_uint32((uint8_t *)&mcdi->alloc_end, alloc_end - 8);
		append_le_uint32((uint8_t *)&mcdi->bad_block_list[i], block);
		mcio_badblock = -1;

		uint32_t clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);

		return (alloc_offset + read_le_uint32((uint8_t *)&mcdi->alloc_end)) / clusters_per_block;
	}

	return sceMcResFullDevice;
}

static int Card_FillBackupBlock1(int32_t block, uint8_t **pagedata, uint8_t *eccdata)
{
	register int r, i;
	int32_t sparesize, page_offset;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	uint8_t *p_ecc;

	int16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	sparesize = pagesize >> 5;

	uint32_t backup_block1 = read_le_uint32((uint8_t *)&mcdi->backup_block1);
	uint32_t backup_block2 = read_le_uint32((uint8_t *)&mcdi->backup_block2);
	uint32_t alloc_offset = read_le_uint32((uint8_t *)&mcdi->alloc_offset);
	uint32_t clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);

	if ((mcio_badblock != 0) && (mcio_badblock != block))
		return sceMcResFailReplace;

	if ((alloc_offset / clusters_per_block) == block) /* this refuse to take care of a bad rootdir cluster */
		return sceMcResFailReplace;

	r = Card_EraseBlock(backup_block2, NULL, NULL);
	if (r != sceMcResSucceed)
		return r;

	r = Card_EraseBlock(backup_block1, NULL, NULL);
	if (r != sceMcResSucceed)
		return r;

	for (i = 0; i < 16; i++) {
		if (read_le_uint32((uint8_t *)&mcdi->bad_block_list[i]) == -1)
			break;
	}

	if (i >= 16)
		return sceMcResFailReplace;

	page_offset = backup_block1 * blocksize;
	p_ecc = (uint8_t *)eccdata;

	for (i = 0; i < blocksize; i++) {
		r = Card_WritePageData(page_offset + i, pagedata[i], p_ecc);
		if (r != sceMcResSucceed)
			return r;
		p_ecc += sparesize;
	}

	mcio_badblock = block;

	i = 15;
	do {
		mcio_replacementcluster[i] = 0;
	} while (--i >= 0);

	return sceMcResSucceed;
}

static int Card_FlushCacheEntry(struct MCCacheEntry *mce)
{
	register int r, i, j, ecc_count;
	register int temp1, temp2, offset, pageindex;
	int32_t clusters_per_block, blocksize, cardtype, pagesize, sparesize, flag, cluster, block;
	struct MCCacheEntry *pmce[16];
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCCacheEntry *mcee;
	uint8_t eccbuf[32];
	uint8_t *p_page, *p_ecc;

	if (mce->wr_flag == 0)
		return sceMcResSucceed;

	pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	int16_t pages_per_cluster = (int16_t)read_le_uint16((uint8_t *)&mcdi->pages_per_cluster);
	cardtype = mcdi->cardtype;

	if (cardtype == 0) {
		mce->wr_flag = 0;
		return sceMcResSucceed;
	}

	uint32_t backup_block1 = read_le_uint32((uint8_t *)&mcdi->backup_block1);
	uint32_t backup_block2 = read_le_uint32((uint8_t *)&mcdi->backup_block2);

	clusters_per_block = (int32_t)read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
	block = mce->cluster / clusters_per_block;
	blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);
	sparesize = pagesize >> 5;
	flag = 0;

	memset((void *)pmce, 0, sizeof(pmce));

	i = 0;
	if (MAX_CACHEENTRY > 0) {
		mcee = (struct MCCacheEntry *)pmcio_entrycache;
		do {
			if (mcee->wr_flag == mce->wr_flag) {
				temp1 = mcee->cluster / clusters_per_block;
				temp2 = mcee->cluster % clusters_per_block;

				if (temp1 == block) {
					pmce[temp2] = (struct MCCacheEntry *)mcee;
					if (mcee->rd_flag == 0)
						flag = 1;
				}
			}
			mcee++;
		} while (++i < MAX_CACHEENTRY);
	}

	if (clusters_per_block > 0) {
		i = 0;
		pageindex = 0;
		cluster = block * clusters_per_block;

		do {
			if (pmce[i] != 0) {
				j = 0;
				offset = 0;
				for (j = 0; j < pages_per_cluster; j++) {
					mcio_pagedata[pageindex + j] = (uint8_t *)(pmce[i]->cl_data + offset);
					offset += pagesize;
				}
			}
			else {
				j = 0;
				do {
					offset = (pageindex + j) * pagesize;
					mcio_pagedata[pageindex + j] = (uint8_t *)(mcio_backupbuf + offset);

					r = Card_ReadPage(((cluster + i) * pages_per_cluster) + j, mcio_backupbuf + offset);
					if (r != sceMcResSucceed)
						return -51;
				} while (++j < pages_per_cluster);
			}

			pageindex += pages_per_cluster;
		} while (++i < clusters_per_block);
	}

lbl1:
	if ((flag != 0) && (mcio_badblock <= 0)) {
		r = Card_EraseBlock(backup_block1, (uint8_t **)mcio_pagedata, mcio_eccdata);
		if (r == sceMcResFailReplace) {
		lbl2:
			r = Card_ReplaceBackupBlock(backup_block1);
			append_le_uint32((uint8_t *)&mcdi->backup_block1, r);
			backup_block1 = r;
			goto lbl1;
		}
		if (r != sceMcResSucceed)
			return -52;

		append_le_uint32((uint8_t *)&mcio_pagebuf, block | 0x80000000);
		p_page = (uint8_t *)mcio_pagebuf;
		p_ecc = (uint8_t *)eccbuf;

		i = 0;
		do {
			if (pagesize < 0)
				ecc_count = (pagesize + 0x7f) >> 7;
			else
				ecc_count = pagesize >> 7;

			if (i >= ecc_count)
				break;

			Card_DataChecksum(p_page, p_ecc);

			p_ecc += 3;
			p_page += 128;
			i++;
		} while (1);

		r = Card_WritePageData(backup_block2 * blocksize, mcio_pagebuf, eccbuf);
		if (r == sceMcResFailReplace)
			goto lbl3;
		if (r != sceMcResSucceed)
			return -53;

		if (r < blocksize) {
			i = 0;
			p_ecc = (uint8_t *)mcio_eccdata;

			do {
				r = Card_WritePageData((backup_block1 * blocksize) + i, mcio_pagedata[i], p_ecc);
				if (r == sceMcResFailReplace)
					goto lbl2;
				if (r != sceMcResSucceed)
					return -54;
				p_ecc += sparesize;
			} while (++i < blocksize);
		}

		r = Card_WritePageData((backup_block2 * blocksize) + 1, mcio_pagebuf, eccbuf);
		if (r == sceMcResFailReplace)
			goto lbl3;
		if (r != sceMcResSucceed)
			return -55;
	}

	r = Card_EraseBlock(block, (uint8_t **)mcio_pagedata, mcio_eccdata);
	if (r == sceMcResFailReplace) {
		r = Card_FillBackupBlock1(block, (uint8_t **)mcio_pagedata, mcio_eccdata);
		for (i = 0; i < clusters_per_block; i++) {
			if (pmce[i] != 0)
				pmce[i]->wr_flag = 0;
		}
		if (r == sceMcResFailReplace)
			return r;
		return -58;
	}
	if (r != sceMcResSucceed)
		return -57;

	if (blocksize > 0) {
		i = 0;
		p_ecc = (uint8_t *)mcio_eccdata;

		do {
			if (pmce[i / pages_per_cluster] == 0) {
				r = Card_WritePageData((block * blocksize) + i, mcio_pagedata[i], p_ecc);
				if (r == sceMcResFailReplace) {
					r = Card_FillBackupBlock1(block, (uint8_t **)mcio_pagedata, mcio_eccdata);
					for (i = 0; i < clusters_per_block; i++) {
						if (pmce[i] != 0)
							pmce[i]->wr_flag = 0;
					}
					if (r == sceMcResFailReplace)
						return r;
					return -58;
				}
				if (r != sceMcResSucceed)
					return -57;
			}
			p_ecc += sparesize;
		} while (++i < blocksize);
	}

	if (blocksize > 0) {
		i = 0;
		p_ecc = (uint8_t *)mcio_eccdata;

		do {
			if (pmce[i / pages_per_cluster] != 0) {
				r = Card_WritePageData((block * blocksize) + i, mcio_pagedata[i], p_ecc);
				if (r == sceMcResFailReplace) {
					r = Card_FillBackupBlock1(block, (uint8_t **)mcio_pagedata, mcio_eccdata);
					for (i = 0; i < clusters_per_block; i++) {
						if (pmce[i] != 0)
							pmce[i]->wr_flag = 0;
					}
					if (r == sceMcResFailReplace)
						return r;
					return -58;
				}
				if (r != sceMcResSucceed)
					return -57;
			}
			p_ecc += sparesize;
		} while (++i < blocksize);
	}

	if (clusters_per_block > 0) {
		i = 0;
		do {
			if (pmce[i] != 0)
				pmce[i]->wr_flag = 0;
		} while (++i < clusters_per_block);
	}

	if ((flag != 0) && (mcio_badblock <= 0)) {
		r = Card_EraseBlock(backup_block2, NULL, NULL);
		if (r == sceMcResFailReplace) {
			goto lbl3;
		}
		if (r != sceMcResSucceed)
			return -58;
	}
	goto lbl_exit;

lbl3:
	r = Card_ReplaceBackupBlock(backup_block2);
	append_le_uint32((uint8_t *)&mcdi->backup_block2, r);
	backup_block2 = r;

	goto lbl1;

lbl_exit:
	return sceMcResSucceed;
}

static int Card_FlushMCCache(void)
{
	register int i, r;
	struct MCCacheEntry **pmce = (struct MCCacheEntry **)pmcio_mccache;
	struct MCCacheEntry *mce;

	i = MAX_CACHEENTRY - 1;

	if (i >= 0) {
		do {
			mce = (struct MCCacheEntry *)pmce[i];
			if (mce->wr_flag != 0) {
				r = Card_FlushCacheEntry((struct MCCacheEntry *)mce);
				if (r != sceMcResSucceed)
					return r;
			}
			i--;
		} while (i >= 0);
	}

	return sceMcResSucceed;
}

static int Card_ReadCluster(int32_t cluster, struct MCCacheEntry **pmce)
{
	int r, i;
	int32_t block, block_offset;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCCacheEntry *mce;

	if (mcio_badblock > 0) {
		uint32_t clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
		uint32_t backup_block1 = read_le_uint32((uint8_t *)&mcdi->backup_block1);

		block = cluster / clusters_per_block;
		block_offset = cluster % clusters_per_block;

		if (block == mcio_badblock) {
			cluster = (backup_block1 * clusters_per_block) + block_offset;
		}
		else {
			if (mcio_badblock > 0) {
				for (i = 0; i < clusters_per_block; i++) {
					if ((mcio_replacementcluster[i] != 0) && (mcio_replacementcluster[i] == cluster)) {
						block_offset = i % clusters_per_block;
						cluster = (backup_block1 * clusters_per_block) + block_offset;
					}
				}
			}
		}
	}

	mce = Card_GetCacheEntry(cluster);
	if (mce == NULL) {
		mce = pmcio_mccache[MAX_CACHEENTRY - 1];

		if (mce->wr_flag != 0) {
			r = Card_FlushCacheEntry((struct MCCacheEntry *)mce);
			if (r != sceMcResSucceed)
				return r;
		}

		mce->cluster = cluster;
		mce->rd_flag = 0;

		uint16_t pages_per_cluster = read_le_uint16((uint8_t *)&mcdi->pages_per_cluster);
		uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);

		for (i = 0; i < pages_per_cluster; i++) {
			r = Card_ReadPage((cluster * pages_per_cluster) + i, (uint8_t *)(mce->cl_data + (i * pagesize)));
			if (r != sceMcResSucceed)
				return sceMcResFailReadCluster;
		}
	}

	Card_AddCacheEntry(mce);
	*pmce = (struct MCCacheEntry *)mce;

	return sceMcResSucceed;
}

/* during a format: blocks already known good (1) or damaged (2), so Sony's
 * formatter doesn't test the same block over and over (it tests a whole block
 * for every cluster it clears, 8 times per block, and ~270 times on 128MB) */
static std::vector<uint8_t> *mcio_fmt_known = NULL;

static int Card_WriteCluster(int32_t cluster, int32_t flag)
{
	register int r, i, j;
	int32_t page, block;
	uint32_t erase_value;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	uint32_t clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);

	block = cluster / clusters_per_block;

	for (i = 0; i < 16; i++) { /* check only 16 bad blocks ? */
		if ((int32_t)read_le_uint32((uint8_t *)&mcdi->bad_block_list[i]) < 0)
			break;
		if (read_le_uint32((uint8_t *)&mcdi->bad_block_list[i]) == block)
			return 0;
	}

	if (flag && mcio_fmt_known && block >= 0 && block < (int32_t)mcio_fmt_known->size() && (*mcio_fmt_known)[block]) {
		if ((*mcio_fmt_known)[block] == 2)
			return 0;	/* damaged */
		/* tested good already: clearing it is all that's left (the test ends erased) */
		r = Card_EraseBlock(block, NULL, NULL);
		if (r == sceMcResFailReplace)
			return 0;
		if (r != sceMcResSucceed)
			return sceMcResChangedCard;
		return 1;
	}

	if (flag) {
		for (i = 1; i < blocksize; i++)
			mcio_pagedata[i] = NULL;

		mcio_pagedata[0] = mcio_pagebuf;

		page = block * blocksize;

		if (mcdi->cardflags & CF_ERASE_ZEROES)
			erase_value = 0xffffffff;
		else
			erase_value = 0x00000000;

		memset(mcio_pagebuf, erase_value, pagesize);

		r = Card_EraseBlock(block, (uint8_t **)mcio_pagedata, (uint8_t *)mcio_eccdata);
		if (r == sceMcResFailReplace)
			return 0;
		if (r != sceMcResSucceed)
			return sceMcResChangedCard;

		for (i = 1; i < blocksize; i++) {
			r = Card_WritePageData(page + i, mcio_pagebuf, mcio_eccdata);
			if (r == sceMcResFailReplace)
				return 0;
			if (r != sceMcResSucceed)
				return sceMcResNoFormat;
		}

		for (i = 1; i < blocksize; i++) {
			r = Card_ReadPage(page + i, mcio_pagebuf);
			if (r == sceMcResNoFormat)
				return 0;
			if (r != sceMcResSucceed)
				return sceMcResFullDevice;

			for (j = 0; j < (pagesize >> 2); j++) {
				if (*((uint32_t *)&mcio_pagebuf + j) != erase_value)
					return sceMcResSucceed;
			}
		}

		r = Card_EraseBlock(block, NULL, NULL);
		if (r != sceMcResSucceed)
			return sceMcResChangedCard;

		r = Card_WritePageData(page, mcio_pagebuf, mcio_eccdata);
		if (r == sceMcResFailReplace)
			return 0;
		if (r != sceMcResSucceed)
			return sceMcResNoFormat;

		r = Card_ReadPage(page, mcio_pagebuf);
		if (r == sceMcResNoFormat)
			return 0;
		if (r != sceMcResSucceed)
			return sceMcResFullDevice;

		for (j = 0; j < (pagesize >> 2); j++) {
			if (*((uint32_t *)&mcio_pagebuf + j) != erase_value)
				return 0;
		}

		r = Card_EraseBlock(block, NULL, NULL);
		if (r == sceMcResFailReplace)
			return 0;
		if (r != sceMcResSucceed)
			return sceMcResFullDevice;

		erase_value = ~erase_value;

		for (i = 0; i < blocksize; i++) {
			r = Card_ReadPage(page + i, mcio_pagebuf);
			if (r != sceMcResSucceed)
				return sceMcResDeniedPermit;

			for (j = 0; j < (pagesize >> 2); j++) {
				if (*((uint32_t *)&mcio_pagebuf + j) != erase_value)
					return 0;
			}
		}
		if (mcio_fmt_known && block >= 0 && block < (int32_t)mcio_fmt_known->size())
			(*mcio_fmt_known)[block] = 1;
	}

	return 1;
}

static int Card_FindFree(int reserve)
{
	register int r;
	int32_t rfree, indirect_index, ifc_index, fat_offset, indirect_offset, fat_index, block;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCCacheEntry *mce1, *mce2 = 0;

	int32_t unknown2 = (int32_t)read_le_uint32((uint8_t *)&mcdi->unknown2);
	int32_t FATentries_per_cluster = (int32_t)read_le_uint32((uint8_t *)&mcdi->FATentries_per_cluster);
	rfree = 0;

	int32_t max_allocatable_clusters = (int32_t)read_le_uint32((uint8_t *)&mcdi->max_allocatable_clusters);

	for (fat_index = unknown2; fat_index < max_allocatable_clusters; fat_index++) {

		indirect_index = fat_index / FATentries_per_cluster;
		fat_offset = fat_index % FATentries_per_cluster;

		if ((fat_offset == 0) || (fat_index == unknown2)) {

			ifc_index = indirect_index / FATentries_per_cluster;
			int32_t ifc = (int32_t)read_le_uint32((uint8_t *)&mcdi->ifc_list[ifc_index]);
			r = Card_ReadCluster(ifc, &mce1);
			if (r != sceMcResSucceed)
				return r;

			indirect_offset = indirect_index % FATentries_per_cluster;
			struct MCFatCluster *fc = (struct MCFatCluster *)mce1->cl_data;
			r = Card_ReadCluster(read_le_uint32((uint8_t *)&fc->entry[indirect_offset]), &mce2);
			if (r != sceMcResSucceed)
				return r;
		}

		struct MCFatCluster *fc = (struct MCFatCluster *)mce2->cl_data;

		if ((int32_t)read_le_uint32((uint8_t *)&fc->entry[fat_offset]) >= 0) {
			int32_t alloc_offset = (int32_t)read_le_uint32((uint8_t *)&mcdi->alloc_offset);
			int32_t clusters_per_block = (int32_t)read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
			block = (alloc_offset + fat_offset) / clusters_per_block;
			if (block != mcio_badblock) {
				if (reserve) {
					append_le_uint32((uint8_t *)&fc->entry[fat_offset], 0xffffffff);
					mce2->wr_flag = 1;
					append_le_uint32((uint8_t *)&mcdi->unknown2, fat_index);
					return fat_index;
				}
				rfree++;
			}
		}
	}

	if (reserve)
		return sceMcResFullDevice;

	return (rfree) ? rfree : sceMcResFullDevice;
}

static int Card_SetFatEntry(int32_t fat_index, int32_t fat_entry)
{
	register int r;
	int32_t ifc_index, indirect_index, indirect_offset, fat_offset;
	struct MCCacheEntry *mce;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	int32_t FATentries_per_cluster = (int32_t)read_le_uint32((uint8_t *)&mcdi->FATentries_per_cluster);

	indirect_index = fat_index / FATentries_per_cluster;
	fat_offset = fat_index % FATentries_per_cluster;

	ifc_index = indirect_index / FATentries_per_cluster;
	indirect_offset = indirect_index % FATentries_per_cluster;

	int32_t ifc = (int32_t)read_le_uint32((uint8_t *)&mcdi->ifc_list[ifc_index]);

	r = Card_ReadCluster(ifc, &mce);
	if (r != sceMcResSucceed)
		return r;

	struct MCFatCluster *fc = (struct MCFatCluster *)mce->cl_data;

	r = Card_ReadCluster(read_le_uint32((uint8_t *)&fc->entry[indirect_offset]), &mce);
	if (r != sceMcResSucceed)
		return r;

	fc = (struct MCFatCluster *)mce->cl_data;

	append_le_uint32((uint8_t *)&fc->entry[fat_offset], fat_entry);
	mce->wr_flag = 1;

	return sceMcResSucceed;
}

static int Card_GetFatEntry(int32_t fat_index, int32_t *fat_entry)
{
	register int r, ifc_index, indirect_index, indirect_offset, fat_offset;
	struct MCCacheEntry *mce;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	int32_t FATentries_per_cluster = (int32_t)read_le_uint32((uint8_t *)&mcdi->FATentries_per_cluster);

	indirect_index = fat_index / FATentries_per_cluster;
	fat_offset = fat_index % FATentries_per_cluster;

	ifc_index = indirect_index / FATentries_per_cluster;
	indirect_offset = indirect_index % FATentries_per_cluster;

	int32_t ifc = (int32_t)read_le_uint32((uint8_t *)&mcdi->ifc_list[ifc_index]);

	r = Card_ReadCluster(ifc, &mce);
	if (r != sceMcResSucceed)
		return r;

	struct MCFatCluster *fc = (struct MCFatCluster *)mce->cl_data;

	r = Card_ReadCluster(read_le_uint32((uint8_t *)&fc->entry[indirect_offset]), &mce);
	if (r != sceMcResSucceed)
		return r;

	fc = (struct MCFatCluster *)mce->cl_data;

	*fat_entry = read_le_uint32((uint8_t *)&fc->entry[fat_offset]);

	return sceMcResSucceed;
}

static int Card_FatRSeek(int fd)
{
	register int r;
	int32_t entries_to_read, fat_index;
	struct MCFHandle *fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	int32_t fat_entry;

	int32_t cluster_size = (int32_t)read_le_uint32((uint8_t *)&mcdi->cluster_size);
	entries_to_read = fh->position / cluster_size;

	if (entries_to_read < fh->clust_offset)
		fat_index = fh->freeclink;
	else {
		fat_index = fh->clink;
		entries_to_read -= fh->clust_offset;
	}

	int32_t alloc_offset = (int32_t)read_le_uint32((uint8_t *)&mcdi->alloc_offset);

	if (entries_to_read == 0) {
		if (fat_index >= 0)
			return fat_index + alloc_offset;

		return sceMcResFullDevice;
	}

	do {
		r = Card_GetFatEntry(fat_index, &fat_entry);
		if (r != sceMcResSucceed)
			return r;

		fat_index = fat_entry;

		if (fat_index >= -1)
			return sceMcResFullDevice;

		entries_to_read--;

		fat_index &= 0x7fffffff;
		fh->clink = fat_index;
		fh->clust_offset = (fh->position / cluster_size) - entries_to_read;

	} while (entries_to_read > 0);

	return fat_index + alloc_offset;
}

static int Card_FatWSeek(int fd) /* modify FAT to hold new content for a file */
{
	register int r;
	int32_t entries_to_write, fat_index, fat_entry;
	struct MCFHandle *fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCCacheEntry *mce;

	int32_t cluster_size = (int32_t)read_le_uint32((uint8_t *)&mcdi->cluster_size);
	entries_to_write = fh->position / cluster_size;

	if ((fh->clust_offset == 0) || (entries_to_write < fh->clust_offset)) {
		fat_index = fh->freeclink;

		if (fat_index < 0) {
			fat_index = Card_FindFree(1);

			if (fat_index < 0)
				return sceMcResFullDevice;

			mce = (struct MCCacheEntry *)*pmcio_mccache;
			fh->freeclink = fat_index;

			r = Card_FileClose(fd);
			if (r != sceMcResSucceed)
				return r;

			Card_AddCacheEntry(mce);
			Card_FlushMCCache();
		}
	}
	else {
		fat_index = fh->clink;
		entries_to_write -= fh->clust_offset;
	}

	if (entries_to_write != 0) {
		do {
			r = Card_GetFatEntry(fat_index, &fat_entry);
			if (r != sceMcResSucceed)
				return r;

			if (fat_entry >= 0xffffffff) {
				r = Card_FindFree(1);
				if (r < 0)
					return r;
				fat_entry = r;
				fat_entry |= 0x80000000;

				mce = (struct MCCacheEntry *)*pmcio_mccache;

				r = Card_SetFatEntry(fat_index, fat_entry);
				if (r != sceMcResSucceed)
					return r;

				Card_AddCacheEntry(mce);
			}

			entries_to_write--;
			fat_index = fat_entry & 0x7fffffff;
		} while (entries_to_write > 0);
	}

	fh->clink = fat_index;
	fh->clust_offset = fh->position / cluster_size;

	return sceMcResSucceed;
}

static int Card_ReadDirEntry(int32_t cluster, int32_t fsindex, struct MCFsEntry **pfse)
{
	register int r, i;
	int32_t maxent, index, clust;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCFatCache *fci = (struct MCFatCache *)&mcio_fatcache;
	struct MCCacheEntry *mce;

	uint32_t cluster_size = (int32_t)read_le_uint32((uint8_t *)&mcdi->cluster_size);

	maxent = 1026 / (cluster_size >> 9);
	index = fsindex / (cluster_size >> 9);

	clust = cluster;
	i = 0;
	if ((cluster == 0) && (index != 0)) {
		if (index < maxent) {
			i = index;
			if ((read_le_uint32((uint8_t *)&fci->entry[index])) >= 0)
				clust = read_le_uint32((uint8_t *)&fci->entry[index]);
		}
		i = 0;
		if (index > 0) {
			do {
				if (i >= maxent)
					break;
				if (read_le_uint32((uint8_t *)&fci->entry[i]) < 0)
					break;
				clust = read_le_uint32((uint8_t *)&fci->entry[i]);
			} while (++i < index);
		}
		i--;
	}

	if (i < index) {
		do {
			r = Card_GetFatEntry(clust, &clust);
			if (r != sceMcResSucceed)
				return r;

			if (clust == 0xffffffff)
				return sceMcResNoEntry;
			clust &= 0x7fffffff;

			i++;
			if (cluster == 0) {
				if (i < maxent)
					append_le_uint32((uint8_t *)&fci->entry[i], clust);
			}
		} while (i < index);
	}

	uint32_t alloc_offset = read_le_uint32((uint8_t *)&mcdi->alloc_offset);

	r = Card_ReadCluster(alloc_offset + clust, &mce);
	if (r != sceMcResSucceed)
		return r;

	*pfse = (struct MCFsEntry *)(mce->cl_data + ((fsindex % (cluster_size >> 9)) << 9));

	return sceMcResSucceed;
}

static int Card_CreateDirEntry(int32_t parent_cluster, int32_t num_entries, int32_t cluster, struct sceMcStDateTime *ctime)
{
	register int r;
	struct MCCacheEntry *mce;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCFsEntry *mfe, *mfe_next, *pfse;

	uint32_t alloc_offset = read_le_uint32((uint8_t *)&mcdi->alloc_offset);

	r = Card_ReadCluster(alloc_offset + cluster, &mce);
	if (r != sceMcResSucceed)
		return r;

	memset(mce->cl_data, 0, MCIO_CLUSTERSIZE);

	mfe = (struct MCFsEntry *)mce->cl_data;
	mfe_next = (struct MCFsEntry *)(mce->cl_data + sizeof(struct MCFsEntry));

	append_le_uint16((uint8_t *)&mfe->mode, sceMcFileAttrReadable | sceMcFileAttrWriteable | sceMcFileAttrExecutable \
		| sceMcFileAttrSubdir | sceMcFile0400 | sceMcFileAttrExists); /* 0x8427 */

	if (ctime == NULL)
		mcio_getmcrtime(&mfe->created);
	else
		append_le_uint64((uint8_t *)&mfe->created, read_le_uint64((uint8_t *)ctime));

	append_le_uint64((uint8_t *)&mfe->modified, read_le_uint64((uint8_t *)&mfe->created));

	append_le_uint32((uint8_t *)&mfe->length, 0);
	append_le_uint32((uint8_t *)&mfe->dir_entry, num_entries);
	append_le_uint32((uint8_t *)&mfe->cluster, parent_cluster);
	strcpy_s(mfe->name, ".");

	if ((parent_cluster == 0) && (num_entries == 0)) {
		/* entry is root directory */
		append_le_uint64((uint8_t *)&mfe_next->created, read_le_uint64((uint8_t *)&mfe->created));
		append_le_uint32((uint8_t *)&mfe->length, 2);
		mfe++;

		append_le_uint16((uint8_t *)&mfe->mode, sceMcFileAttrWriteable | sceMcFileAttrExecutable | sceMcFileAttrSubdir \
			| sceMcFile0400 | sceMcFileAttrExists | sceMcFileAttrHidden); /* 0xa426 */

		append_le_uint32((uint8_t *)&mfe->dir_entry, 0);
		append_le_uint32((uint8_t *)&mfe->cluster, 0);
	}
	else {
		/* entry is normal "." / ".." */
		Card_ReadDirEntry(parent_cluster, 0, &pfse);

		append_le_uint64((uint8_t *)&mfe_next->created, read_le_uint64((uint8_t *)&pfse->created));
		mfe++;

		append_le_uint16((uint8_t *)&mfe->mode, sceMcFileAttrReadable | sceMcFileAttrWriteable | sceMcFileAttrExecutable \
			| sceMcFileAttrSubdir | sceMcFile0400 | sceMcFileAttrExists); /* 0x8427 */

		append_le_uint32((uint8_t *)&mfe->dir_entry, read_le_uint32((uint8_t *)&pfse->dir_entry));
		append_le_uint32((uint8_t *)&mfe->cluster, read_le_uint32((uint8_t *)&pfse->cluster));
	}

	append_le_uint64((uint8_t *)&mfe->modified, read_le_uint64((uint8_t *)&mfe->created));
	append_le_uint32((uint8_t *)&mfe->length, 0);
	strcpy_s(mfe->name, "..");

	mce->wr_flag = 1;

	return sceMcResSucceed;
}

static int Card_GetDirInfo(struct MCFsEntry *pfse, char *filename, struct MCCacheDir *pcd, int32_t unknown_flag)
{
	register int i, r;
	int32_t ret, len, pos;
	struct MCFsEntry *fse;

	pos = mcio_chrpos(filename, '/');
	if (pos < 0)
		pos = strlen(filename);

	ret = 0;
	if ((pos == 2) && (!strncmp(filename, "..", 2))) {

		r = Card_ReadDirEntry((int32_t)read_le_uint32((uint8_t *)&pfse->cluster), 0, &fse);
		if (r != sceMcResSucceed)
			return r;

		r = Card_ReadDirEntry(fse->cluster, 0, &fse);
		if (r != sceMcResSucceed)
			return r;

		int32_t cluster = (int32_t)read_le_uint32((uint8_t *)&fse->cluster);
		int32_t dir_entry = (int32_t)read_le_uint32((uint8_t *)&fse->dir_entry);

		if (pcd) {
			pcd->cluster = cluster;
			pcd->fsindex = dir_entry;
		}

		r = Card_ReadDirEntry(cluster, dir_entry, &fse);
		if (r != sceMcResSucceed)
			return r;

		memcpy((void *)pfse, (void *)fse, sizeof(struct MCFsEntry));

		uint16_t mode = read_le_uint16((uint8_t *)&fse->mode);

		if ((mode & sceMcFileAttrHidden) != 0) {
			ret = 1;
		}

		if ((pcd == NULL) || (pcd->maxent < 0))
			return sceMcResSucceed;
	}
	else {
		if ((pos == 1) && (!strncmp(filename, ".", 1))) {

			r = Card_ReadDirEntry((int32_t)read_le_uint32((uint8_t *)&pfse->cluster), 0, &fse);
			if (r != sceMcResSucceed)
				return r;

			int32_t cluster = (int32_t)read_le_uint32((uint8_t *)&fse->cluster);
			int32_t dir_entry = (int32_t)read_le_uint32((uint8_t *)&fse->dir_entry);

			if (pcd) {
				pcd->cluster = cluster;
				pcd->fsindex = dir_entry;
			}

			uint16_t mode = read_le_uint16((uint8_t *)&fse->mode);

			ret = 1;
			if ((mode & sceMcFileAttrHidden) != 0) {
				if ((pcd == NULL) || (pcd->maxent < 0))
					return sceMcResSucceed;
			}
			else {
				if ((pcd == NULL) || (pcd->maxent < 0))
					return sceMcResSucceed;
			}
		}
	}

	uint32_t length = read_le_uint32((uint8_t *)&pfse->length);

	if ((pcd) && (pcd->maxent >= 0))
		pcd->maxent = length;

	if (length > 0) {

		i = 0;
		do {
			r = Card_ReadDirEntry((int32_t)read_le_uint32((uint8_t *)&pfse->cluster), i, &fse);
			if (r != sceMcResSucceed)
				return r;

			uint16_t mode = read_le_uint16((uint8_t *)&fse->mode);
			if (((mode & sceMcFileAttrExists) == 0) && (pcd) && (i < pcd->maxent))
				pcd->maxent = i;

			if (unknown_flag) {
				if ((mode & sceMcFileAttrExists) == 0)
					continue;
			}
			else {
				if ((mode & sceMcFileAttrExists) != 0)
					continue;
			}

			if (ret != 0)
				continue;

			if ((pos >= 11) && (!strncmp(&filename[10], &fse->name[10], pos - 10))) {
				len = pos;
				if (strlen(fse->name) >= pos)
					len = strlen(fse->name);

				if (!strncmp(filename, fse->name, len))
					goto continue_check;
			}

			if (strlen(fse->name) >= pos)
				len = strlen(fse->name);
			else
				len = pos;

			if (strncmp(filename, fse->name, len))
				continue;

		continue_check:
			ret = 1;

			if (pcd == NULL)
				break;

			pcd->fsindex = i;
			pcd->cluster = (int32_t)read_le_uint32((uint8_t *)&pfse->cluster);

			if (pcd->maxent < 0)
				break;

		} while (++i < read_le_uint32((uint8_t *)&pfse->length));
	}

	if (ret == 2)
		return 2;

	return ((ret < 1) ? 1 : 0);
}

static int Card_SetDirEntryState(int32_t cluster, int32_t fsindex, int32_t flags)
{
	register int r, i;
	int32_t fat_index, fat_entry;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCFsEntry *fse;

	r = Card_ReadDirEntry(cluster, fsindex, &fse);
	if (r != sceMcResSucceed)
		return r;

	if (fse->name[0] == '.') {
		if ((fse->name[1] == 0) || (fse->name[1] == '.'))
			return sceMcResNoEntry;
	}

	i = 0;
	do {
		if (mcio_fdhandles[i].status == 0)
			continue;

		if (mcio_fdhandles[i].cluster != cluster)
			continue;

		if (mcio_fdhandles[i].fsindex == fsindex)
			return sceMcResDeniedPermit;

	} while (++i < MAX_FDHANDLES);

	uint16_t mode = read_le_uint16((uint8_t *)&fse->mode);

	if (flags == 0)
		append_le_uint16((uint8_t *)&fse->mode, mode & (sceMcFileAttrExists - 1));
	else
		append_le_uint16((uint8_t *)&fse->mode, mode | sceMcFileAttrExists);

	struct MCCacheEntry *mce = (struct MCCacheEntry *)*pmcio_mccache;
	mce->wr_flag = -1;

	fat_index = read_le_uint32((uint8_t *)&fse->cluster);

	if (fat_index >= 0) {
		if (fat_index < read_le_uint32((uint8_t *)&mcdi->unknown2))
			append_le_uint32((uint8_t *)&mcdi->unknown2, fat_index);
		append_le_uint32((uint8_t *)&mcdi->unknown5, -1);

		do {
			r = Card_GetFatEntry(fat_index, &fat_entry);
			if (r != sceMcResSucceed)
				return r;

			if (flags == 0) {
				fat_entry &= 0x7fffffff;
				if (fat_index < read_le_uint32((uint8_t *)&mcdi->unknown2))
					append_le_uint32((uint8_t *)&mcdi->unknown2, fat_entry);
			}
			else
				fat_entry |= 0x80000000;

			r = Card_SetFatEntry(fat_index, fat_entry);
			if (r != sceMcResSucceed)
				return r;

			fat_index = fat_entry & 0x7fffffff;

		} while (fat_index != 0x7fffffff);
	}

	return sceMcResSucceed;
}

static int Card_CacheDirEntry(char *filename, struct MCCacheDir *pcacheDir, struct MCFsEntry **pfse, int unknown_flag)
{
	register int r;
	int32_t fsindex, cluster, fmode;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCFsEntry *fse;
	struct MCCacheDir cacheDir;
	char *p;

	if (pcacheDir == NULL) {
		pcacheDir = &cacheDir;
		pcacheDir->maxent = -1;
	}

	p = (char *)filename;
	if (*p == '/') {
		p++;
		cluster = 0;
		fsindex = 0;
	}
	else {
		cluster = read_le_uint32((uint8_t *)&mcdi->rootdir_cluster2);
		fsindex = read_le_uint32((uint8_t *)&mcdi->unknown1);
	}

	r = Card_ReadDirEntry(cluster, fsindex, &fse);
	if (r != sceMcResSucceed)
		return r;

	if (*p == 0) {
		uint16_t mode = read_le_uint16((uint8_t *)&fse->mode);
		if (!(mode & sceMcFileAttrExists))
			return 2;

		if (pcacheDir == NULL) {
			*pfse = (struct MCFsEntry *)fse;
			return sceMcResSucceed;
		}

		memcpy((void *)&mcio_dircache[0], (void *)fse, sizeof(struct MCFsEntry));

		r = Card_GetDirInfo((struct MCFsEntry *)&mcio_dircache[0], ".", pcacheDir, unknown_flag);

		Card_ReadDirEntry(pcacheDir->cluster, pcacheDir->fsindex, pfse);

		if (r > 0)
			return 2;

		return r;

	}
	else {

		do {
			fmode = sceMcFileAttrReadable | sceMcFileAttrExecutable;
			uint16_t mode = read_le_uint16((uint8_t *)&fse->mode);
			if ((mode & fmode) != fmode)
				return sceMcResDeniedPermit;

			memcpy((void *)&mcio_dircache[0], (void *)fse, sizeof(struct MCFsEntry));

			r = Card_GetDirInfo((struct MCFsEntry *)&mcio_dircache[0], p, pcacheDir, unknown_flag);

			if (r > 0) {
				if (mcio_chrpos(p, '/') >= 0)
					return 2;

				pcacheDir->cluster = cluster;
				pcacheDir->fsindex = fsindex;

				return 1;
			}

			r = mcio_chrpos(p, '/');
			if ((r >= 0) && (p[r + 1] != 0)) {
				p += mcio_chrpos(p, '/') + 1;
				cluster = pcacheDir->cluster;
				fsindex = pcacheDir->fsindex;

				Card_ReadDirEntry(cluster, fsindex, &fse);
			}
			else {
				Card_ReadDirEntry(pcacheDir->cluster, pcacheDir->fsindex, pfse);

				return sceMcResSucceed;
			}
		} while (*p != 0);
	}
	return sceMcResSucceed;
}

static int Card_GetDirEntryCluster(int32_t cluster, int32_t fsindex)
{
	int r, i;
	int32_t maxent, index, clust;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCFatCache *fci = (struct MCFatCache *)&mcio_fatcache;

	uint32_t cluster_size = (int32_t)read_le_uint32((uint8_t *)&mcdi->cluster_size);

	maxent = 1026 / (cluster_size >> 9);
	index = fsindex / (cluster_size >> 9);

	clust = cluster;
	i = 0;
	if ((cluster == 0) && (index != 0)) {
		if (index < maxent) {
			i = index;
			if ((read_le_uint32((uint8_t *)&fci->entry[index])) >= 0)
				clust = read_le_uint32((uint8_t *)&fci->entry[index]);
		}
		i = 0;
		if (index > 0) {
			do {
				if (i >= maxent)
					break;
				if (read_le_uint32((uint8_t *)&fci->entry[i]) < 0)
					break;
				clust = read_le_uint32((uint8_t *)&fci->entry[i]);
			} while (++i < index);
		}
		i--;
	}

	if (i < index) {
		do {
			r = Card_GetFatEntry(clust, &clust);
			if (r != sceMcResSucceed)
				return r;

			if (clust == 0xffffffff)
				return sceMcResNoEntry;
			clust &= 0x7fffffff;

			i++;
			if (cluster == 0) {
				if (i < maxent)
					append_le_uint32((uint8_t *)&fci->entry[i], clust);
			}
		} while (i < index);
	}

	uint32_t alloc_offset = read_le_uint32((uint8_t *)&mcdi->alloc_offset);

	return clust + alloc_offset;
}

static int Card_CheckBackupBlocks(void)
{
	register int r1, r2, r;
	int32_t value1, value2, eccsize;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCCacheEntry *mce;
	int32_t *pagebuf = (int32_t *)&mcio_pagebuf;

	uint32_t backup_block1 = read_le_uint32((uint8_t *)&mcdi->backup_block1);
	uint32_t backup_block2 = read_le_uint32((uint8_t *)&mcdi->backup_block2);
	uint32_t clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);
	uint16_t pages_per_cluster = read_le_uint16((uint8_t *)&mcdi->pages_per_cluster);

	/* First check backup block2 to see if it's in erased state */
	r1 = Card_ReadPage(backup_block2 * blocksize, mcio_pagebuf);

	value1 = *pagebuf;
	if (((mcdi->cardflags & CF_ERASE_ZEROES) != 0) && (value1 == 0))
		value1 = -1;
	if (value1 != -1)
		value1 = value1 & 0x7fffffff;

	r2 = Card_ReadPage((backup_block2 * blocksize) + 1, mcio_pagebuf);

	value2 = *pagebuf;
	if (((mcdi->cardflags & CF_ERASE_ZEROES) != 0) && (value2 == 0))
		value2 = -1;
	if (value2 != -1)
		value2 = value2 & 0x7fffffff;

	if ((value1 != -1) && (value2 == -1))
		goto check_done;
	if ((r1 < 0) || (r2 < 0))
		goto check_done;

	if ((value1 == -1) && (value1 == value2))
		return sceMcResSucceed;

	/* backup block2 is not erased, so programming is assumed to have not been completed
	 * reads content of backup block1
	 */
	for (r1 = 0; r1 < clusters_per_block; r1++) {

		Card_ReadCluster((backup_block1 * clusters_per_block) + r1, &mce);
		mce->rd_flag = 1;

		for (r2 = 0; r2 < pages_per_cluster; r2++) {
			mcio_pagedata[(r1 * ((pages_per_cluster << 16) >> 16)) + r2] = \
				(uint8_t *)(mce->cl_data + (r2 * pagesize));
		}
	}

	/* Erase the block where data must be written */
	r = Card_EraseBlock(value1, (uint8_t **)mcio_pagedata, (uint8_t *)mcio_eccdata);
	if (r != sceMcResSucceed)
		return r;

	/* Write the block */
	for (r1 = 0; r1 < blocksize; r1++) {

		eccsize = pagesize;
		if (eccsize < 0)
			eccsize += 0x1f;
		eccsize = eccsize >> 5;

		r = Card_WritePageData((value1 * ((blocksize << 16) >> 16)) + r1, \
			mcio_pagedata[r1], (uint8_t *)(mcio_eccdata + (eccsize * r1)));

		if (r != sceMcResSucceed)
			return r;
	}

	for (r1 = 0; r1 < clusters_per_block; r1++)
		Card_FreeCluster((backup_block1 * clusters_per_block) + r1);

check_done:
	/* Finally erase backup block2 */
	return Card_EraseBlock(backup_block2, NULL, NULL);
}

static int Card_SetDeviceInfo(void)
{
	int32_t r, allocatable_clusters_per_card, iscluster_valid, current_allocatable_cluster, cluster_cnt;
	struct MCDevInfo *mcdi = &mcio_devinfo;
	struct MCFsEntry *pfse;

	memset((void *)mcdi, 0, sizeof(struct MCDevInfo));

	r = Card_SetDeviceSpecs();
	if (r != sceMcResSucceed)
		return sceMcResFailSetDeviceSpecs;

	r = Card_ReadPage(0, mcio_pagebuf);
	if (r == sceMcResNoFormat)
		return sceMcResNoFormat; /* should rebuild a valid superblock here */
	if (r != sceMcResSucceed)
		return sceMcResFailIO;

	if (strncmp(SUPERBLOCK_MAGIC, (char *)mcio_pagebuf, 28) != 0)
		return sceMcResNoFormat;

	if (((mcio_pagebuf[28] - 48) == 1) && ((mcio_pagebuf[30] - 48) == 0)) /* check ver major & minor */
		return sceMcResNoFormat;

	uint8_t *p = (uint8_t *)mcdi;
	for (r = 0; r < 336; r++)
		p[r] = mcio_pagebuf[r];

	mcdi->cardtype = sceMcTypePS2; /* <-- */

	r = Card_CheckBackupBlocks();
	if (r != sceMcResSucceed)
		return sceMcResFailCheckBackupBlocks;

	r = Card_ReadDirEntry(0, 0, &pfse);
	if (r != sceMcResSucceed)
		return sceMcResNoFormat;

	if (strcmp(pfse->name, ".") != 0)
		return sceMcResNoFormat;

	if (Card_ReadDirEntry(0, 1, &pfse) != sceMcResSucceed)
		return -45;

	if (strcmp(pfse->name, "..") != 0)
		return sceMcResNoFormat;

	append_le_uint32((uint8_t *)&mcdi->cardform, 1);

	uint32_t clusters_per_block, alloc_offset, alloc_end, backup_block2;
	clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
	alloc_offset = read_le_uint32((uint8_t *)&mcdi->alloc_offset);
	alloc_end = read_le_uint32((uint8_t *)&mcdi->alloc_end);
	backup_block2 = read_le_uint32((uint8_t *)&mcdi->backup_block2);

	if (((mcio_pagebuf[28] - 48) == 1) && ((mcio_pagebuf[30] - 48) == 1)) { /* check ver major & minor */
		if ((clusters_per_block * backup_block2) == alloc_end)
			append_le_uint32((uint8_t *)&mcdi->alloc_end, (clusters_per_block * backup_block2) - alloc_offset);
	}

	uint32_t hi, lo, temp, clusters_per_card;

	clusters_per_card = read_le_uint32((uint8_t *)&mcdi->clusters_per_card);

	long_multiply(clusters_per_card, 0x10624dd3, &hi, &lo);
	temp = (hi >> 6) - (clusters_per_card >> 31);
	allocatable_clusters_per_card = (((((temp << 5) - temp) << 2) + temp) << 3) + 1;
	iscluster_valid = 0;
	cluster_cnt = 0;
	current_allocatable_cluster = alloc_offset;

	while (cluster_cnt < allocatable_clusters_per_card) {
		if (current_allocatable_cluster >= clusters_per_card)
			break;

		if (((current_allocatable_cluster % clusters_per_block) == 0) \
			|| (alloc_offset == current_allocatable_cluster)) {
			iscluster_valid = 1;
			for (r = 0; r < 16; r++) {
				if ((current_allocatable_cluster / clusters_per_block) == read_le_uint32((uint8_t *)&mcdi->bad_block_list[r]))
					iscluster_valid = 0;
			}
		}
		if (iscluster_valid == 1)
			cluster_cnt++;
		current_allocatable_cluster++;
	}

	append_le_uint32((uint8_t *)&mcdi->max_allocatable_clusters, current_allocatable_cluster - alloc_offset);

	return sceMcResSucceed;
}

static int Card_ReportBadBlocks(void)
{
	register int r, i;
	int32_t block, bad_blocks, page, erase_byte, err_cnt, err_limit;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	uint8_t *p;

	memset((void *)mcdi->bad_block_list, -1, 128);

	if ((mcdi->cardflags & CF_BAD_BLOCK) == 0)
		return sceMcResSucceed;

	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);
	uint32_t clusters_per_card = read_le_uint32((uint8_t *)&mcdi->clusters_per_card);
	uint32_t clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);

	err_limit = (((pagesize << 16) >> 16) + ((pagesize << 16) >> 31)) >> 1;

	erase_byte = 0x00;
	if ((mcdi->cardflags & CF_ERASE_ZEROES) != 0)
		erase_byte = 0xff;

	for (block = 0, bad_blocks = 0; (block < (clusters_per_card / clusters_per_block)) && (bad_blocks < 16); block++) {

		err_cnt = 0;
		for (page = 0; page < 2; page++) {
			r = Card_ReadPage((block * blocksize) + page, mcio_pagebuf);
			if (r == sceMcResNoFormat) {
				append_le_uint32((uint8_t *)&mcdi->bad_block_list[bad_blocks], block);
				bad_blocks++;
				break;
			}
			if (r != sceMcResSucceed)
				return r;

			if ((mcdi->cardflags & CF_USE_ECC) == 0) {
				p = (uint8_t *)&mcio_pagebuf;
				for (i = 0; i < pagesize; i++) {
					/* check if the content of page is clean */
					if (*p++ != erase_byte)
						err_cnt++;

					if (err_cnt >= err_limit) {
						append_le_uint32((uint8_t *)&mcdi->bad_block_list[bad_blocks], block);
						bad_blocks++;
						break;
					}
				}
			}
		}
	}

	return sceMcResSucceed;
}

static int Card_Unformat(void)
{
	register int r, i, j, z, l;
	int32_t pageword_cnt, page, blocks_on_card, erase_byte, err_cnt;
	uint32_t erase_value;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);
	uint32_t clusters_per_card = read_le_uint32((uint8_t *)&mcdi->clusters_per_card);
	uint32_t clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);

	pageword_cnt = pagesize >> 2;
	blocks_on_card = clusters_per_card / clusters_per_block;

	if (mcdi->cardflags & CF_ERASE_ZEROES)
		erase_value = 0xffffffff;
	else
		erase_value = 0x00000000;

	memset(mcio_pagebuf, erase_value, pagesize);
	memset(mcio_eccdata, erase_value, 128);

	erase_byte = erase_value & 0xff;

	for (i = 1; i < blocks_on_card; i++) {
		page = i * blocksize;
		if (read_le_uint32((uint8_t *)&mcdi->cardform) > 0) {
			j = 0;
			for (j = 0; j < 16; j++) {
				if (read_le_uint32((uint8_t *)&mcdi->bad_block_list[j]) <= 0) {
					j = 16;
					goto lbl1;
				}
				if (read_le_uint32((uint8_t *)&mcdi->bad_block_list[j]) == i)
					goto lbl1;
			}
		}
		else {
			err_cnt = 0;
			j = -1;
			for (z = 0; z < blocksize; z++) {
				r = Card_ReadPage(page + z, mcio_pagebuf);
				if (r == sceMcResNoFormat) {
					j = -2;
					break;
				}
				if (r != sceMcResSucceed)
					return -42;

				if ((mcdi->cardflags & CF_USE_ECC) == 0) {
					for (l = 0; l < pagesize; l++) {
						if (mcio_pagebuf[l] != erase_byte)
							err_cnt++;
						if (err_cnt >= (clusters_per_block << 6)) {
							j = 16;
							break;
						}
					}
					if (j != -1)
						break;
				}
			}
		}

		if (((mcdi->cardflags & CF_USE_ECC) != 0) && (j == -1))
			j = 16;
	lbl1:
		if (j == 16) {
			r = Card_EraseBlock(i, NULL, NULL);
			if (r != sceMcResSucceed)
				return -43;
		}
		else {
			memset(mcio_pagebuf, erase_value, pagesize);
			for (z = 0; z < blocksize; z++) {
				r = Card_WritePageData(page + z, mcio_pagebuf, mcio_eccdata);
				if (r != sceMcResSucceed)
					return -44;
			}
		}
	}

	r = Card_EraseBlock(0, NULL, NULL);
	if (r != sceMcResSucceed)
		return -45;

	return sceMcResSucceed;
}

static int Card_Format(void)
{
	register int r, i;
	int32_t size, ifc_index, indirect_offset, allocatable_clusters_per_card;
	int32_t ifc_length, fat_length, fat_entry, alloc_offset;
	register int j = 0, z = 0;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCCacheEntry *mce = 0;

	if (read_le_uint32((uint8_t *)&mcdi->cardform) == sceMcResNoFormat) {
		for (i = 0; i < 32; i++)
			append_le_uint32((uint8_t *)&mcdi->bad_block_list[i], -1);
		append_le_uint32((uint8_t *)&mcdi->rootdir_cluster, 0);
		append_le_uint32((uint8_t *)&mcdi->rootdir_cluster2, 0);
		goto lbl1;
	}

	if ((int32_t)read_le_uint32((uint8_t *)&mcdi->cardform) > 0) {
		if (((mcdi->version[0] - 48) >= 2) || ((mcdi->version[2] - 48) >= 2))
			goto lbl1;
	}

	r = Card_ReportBadBlocks();
	if ((r != sceMcResSucceed) && (r != sceMcResNoFormat))
		return sceMcResChangedCard;

lbl1:
	/* set superblock magic & version */
	memset((void *)&mcdi->magic, 0, sizeof(mcdi->magic) + sizeof(mcdi->version));
	memcpy((uint8_t *)mcdi->magic, SUPERBLOCK_MAGIC, sizeof(mcdi->magic));
	memcpy((uint8_t *)mcdi->version, SUPERBLOCK_VERSION, strlen(SUPERBLOCK_VERSION));	/* the rest stays zero */

	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);
	uint32_t cluster_size = read_le_uint32((uint8_t *)&mcdi->cluster_size);
	uint32_t clusters_per_card = read_le_uint32((uint8_t *)&mcdi->clusters_per_card);
	uint32_t FATentries_per_cluster = read_le_uint32((uint8_t *)&mcdi->FATentries_per_cluster);

	/* clear the clusters of the first block (8 on a 16-page-block card, like a PS2 does) */
	size = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
	append_le_uint32((uint8_t *)&mcdi->cardform, -1);

	if (size <= 0)
		size = 8;

	/* clear first 8 clusters */
	for (i = 0; i < size; i++) {
		r = Card_WriteCluster(i, 1);
		if (r == 0)
			return sceMcResNoFormat;

		if (r != 1)
			return -40;
	}

	fat_length = (((clusters_per_card << 2) - 1) / cluster_size) + 1; /* get length of fat in clusters */
	ifc_length = (((fat_length << 2) - 1) / cluster_size) + 1; /* get number of needed ifc clusters    */

	if (!(ifc_length <= 32)) {
		ifc_length = 32;
		fat_length = FATentries_per_cluster << 5;
	}

	/* clear ifc clusters */
	for (j = 0; j < ifc_length; j++) {
		if (i >= clusters_per_card)
			return sceMcResNoFormat;

		for (; i < clusters_per_card; i++) {
			if (Card_WriteCluster(i, 1) != 0)
				break;
		}

		if (i >= clusters_per_card)
			return sceMcResNoFormat;

		append_le_uint32((uint8_t *)&mcdi->ifc_list[j], i);
		i++;
	}

	/* read ifc clusters to mc cache and clear fat clusters */
	if (fat_length > 0) {
		j = 0;

		do {
			ifc_index = j / FATentries_per_cluster;
			indirect_offset = j % FATentries_per_cluster;

			if (indirect_offset == 0) {
				if (Card_ReadCluster(read_le_uint32((uint8_t *)&mcdi->ifc_list[ifc_index]), &mce) != sceMcResSucceed)
					return -42;
				mce->wr_flag = 1;
			}

			if (i >= clusters_per_card)
				return sceMcResNoFormat;

			do {
				r = Card_WriteCluster(i, 1);
				if (r == 1)
					break;

				if (r < 0)
					return -43;

				i++;
			} while (i < clusters_per_card);

			if (i >= clusters_per_card)
				return sceMcResNoFormat;

			j++;
			struct MCFatCluster *fc = (struct MCFatCluster *)mce->cl_data;
			append_le_uint32((uint8_t *)&fc->entry[indirect_offset], i);
			i++;

		} while (j < fat_length);
	}
	alloc_offset = i;

	append_le_uint32((uint8_t *)&mcdi->backup_block1, 0);
	append_le_uint32((uint8_t *)&mcdi->backup_block2, 0);

	uint32_t clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);

	/* clear backup blocks */
	for (i = (clusters_per_card / clusters_per_block) - 1; i > 0; i--) {

		r = Card_WriteCluster(clusters_per_block * i, 1);
		if (r < 0)
			return -44;

		if ((r != 0) && (read_le_uint32((uint8_t *)&mcdi->backup_block1) == 0))
			append_le_uint32((uint8_t *)&mcdi->backup_block1, i);
		else if ((r != 0) && (read_le_uint32((uint8_t *)&mcdi->backup_block2) == 0)) {
			append_le_uint32((uint8_t *)&mcdi->backup_block2, i);
			break;
		}
	}

	/* set backup block2 to erased state */
	if (Card_EraseBlock(read_le_uint32((uint8_t *)&mcdi->backup_block2), NULL, NULL) != sceMcResSucceed)
		return -45;

	uint32_t hi, lo, temp;

	long_multiply(clusters_per_card, 0x10624dd3, &hi, &lo);
	temp = (hi >> 6) - (clusters_per_card >> 31);
	allocatable_clusters_per_card = (((((temp << 5) - temp) << 2) + temp) << 3) + 1;
	j = alloc_offset;

	/* checking for bad allocated clusters and building FAT */
	if (j < i * clusters_per_block) {
		z = 0;
		do { /* quick check for bad clusters */
			r = Card_WriteCluster(j, 0);
			if (r == 1) {
				if (z == 0) {
					append_le_uint32((uint8_t *)&mcdi->alloc_offset, j);
					append_le_uint32((uint8_t *)&mcdi->rootdir_cluster, 0);
					fat_entry = 0xffffffff; /* marking rootdir end */
				}
				else
					fat_entry = 0x7fffffff; /* marking free cluster */
				z++;
				if (z == allocatable_clusters_per_card)
					append_le_uint32((uint8_t *)&mcdi->max_allocatable_clusters, (j - mcdi->alloc_offset) + 1);
			}
			else {
				if (r != 0)
					return -45;
				fat_entry = 0xfffffffd; /* marking bad cluster */
			}

			if (Card_SetFatEntry(j - read_le_uint32((uint8_t *)&mcdi->alloc_offset), fat_entry) != sceMcResSucceed)
				return -46;

			j++;
		} while (j < (i * clusters_per_block));
	}

	append_le_uint32((uint8_t *)&mcdi->alloc_end, (i * clusters_per_block) - read_le_uint32((uint8_t *)&mcdi->alloc_offset));

	if (read_le_uint32((uint8_t *)&mcdi->max_allocatable_clusters) == 0)
		append_le_uint32((uint8_t *)&mcdi->max_allocatable_clusters, i * clusters_per_block);

	if (z < clusters_per_block)
		return sceMcResNoFormat;

	/* read superblock to mc cache */
	for (i = 0; i < sizeof(struct MCDevInfo); i += MCIO_CLUSTERSIZE) {
		if (i < 0)
			size = i + (MCIO_CLUSTERSIZE - 1);
		else
			size = i;

		if (Card_ReadCluster(size >> 10, &mce) != sceMcResSucceed)
			return -48;

		size = MCIO_CLUSTERSIZE;
		mce->wr_flag = 1;

		if ((sizeof(struct MCDevInfo) - i) <= 1024)
			size = sizeof(struct MCDevInfo) - i;

		memcpy((void *)mce->cl_data, (void *)(mcdi + i), size);
	}

	append_le_uint32((uint8_t *)&mcdi->unknown1, 0);
	append_le_uint32((uint8_t *)&mcdi->unknown2, 0);
	append_le_uint32((uint8_t *)&mcdi->unknown5, -1);
	append_le_uint32((uint8_t *)&mcdi->rootdir_cluster2, mcdi->rootdir_cluster);

	/* Create root dir */
	if (Card_CreateDirEntry(0, 0, 0, NULL) != sceMcResSucceed)
		return -49;

	/* finally flush cache to memcard */
	r = Card_FlushMCCache();
	if (r != sceMcResSucceed)
		return r;

	append_le_uint32((uint8_t *)&mcdi->cardform, 1);

	return sceMcResSucceed;
}

static int Card_Delete(char *filename, int flags)
{
	register int r, i;
	struct MCCacheDir cacheDir;
	struct MCFsEntry *fse1, *fse2;

	r = Card_CacheDirEntry(filename, &cacheDir, &fse1, ((uint32_t)(flags < 1)) ? 1 : 0);
	if (r > 0)
		return sceMcResNoEntry;
	if (r < 0)
		return r;

	uint16_t mode = read_le_uint16((uint8_t *)&fse1->mode);
	if (!flags) {
		if (!(mode & sceMcFileAttrExists))
			return sceMcResNoEntry;
	}
	else {
		if (mode & sceMcFileAttrExists)
			return sceMcResNoEntry;
	}

	int32_t cluster = (int32_t)read_le_uint32((uint8_t *)&fse1->cluster);
	int32_t dir_entry = (int32_t)read_le_uint32((uint8_t *)&fse1->dir_entry);
	int32_t length = (int32_t)read_le_uint32((uint8_t *)&fse1->length);

	if (!cluster && !dir_entry)
		return sceMcResNoEntry;

	i = 2;
	if ((!flags) && (mode & sceMcFileAttrSubdir) && (i < length)) {
		do {
			r = Card_ReadDirEntry(cluster, i, &fse2);
			if (r != sceMcResSucceed)
				return r;

			if (read_le_uint16((uint8_t *)&fse2->mode) & sceMcFileAttrExists)
				return sceMcResNotEmpty;

		} while (++i < length);
	}

	r = Card_SetDirEntryState(cacheDir.cluster, cacheDir.fsindex, flags);
	if (r != sceMcResSucceed)
		return r;

	r = Card_FlushMCCache();
	if (r != sceMcResSucceed)
		return r;

	return sceMcResSucceed;
}

static int Card_Probe(void)
{
	int r;
	struct MCDevInfo *mcdi;

	r = Card_Changed();
	if (r == sceMcResSucceed) {
		r = mcio_devinfo.cardform;
		if (r)
			return sceMcResSucceed;
	}
	else {
		r = CardAuth_Reset();
		if (r != sceMcResSucceed)
			return r;

		r = Card_Authentificate();
		if (r != sceMcResSucceed)
			return r;
	}

	r = Card_Validate();
	if (r != sceMcResSucceed)
		return r;

	Card_ClearCache();

	r = Card_SetTerminationCode();
	if (r != sceMcResSucceed)
		return r;

	r = Card_SetDeviceInfo();
	if (r == sceMcResSucceed)
		return sceMcResChangedCard;

	if (r != sceMcResNoFormat)
		return sceMcResFailDetect2;

	mcdi = &mcio_devinfo;
	append_le_uint32((uint8_t *)&mcdi->cardform, r);

	return r;
}

static void Card_InvFileHandles(void)
{
	register int i;
	struct MCFHandle *fh = (struct MCFHandle *)&mcio_fdhandles[0];

	for (i = 0; i < MAX_FDHANDLES; i++) {
		fh->status = 0;
		fh++;
	}
}

static int Card_FileOpen(char *filename, int flags)
{
	register int i, r;
	int32_t fd, fsindex, fsoffset, fat_index, rdflag, wrflag, pos, mcfree;
	struct MCFHandle *fh, *fh2;
	struct MCCacheDir cacheDir;
	struct MCFsEntry *fse1, *fse2;
	struct MCCacheEntry *mce;
	char *p;
	int32_t fat_entry;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	if ((flags & sceMcFileCreateFile) != 0)
		flags |= sceMcFileAttrWriteable;

	if (filename[0] == 0)
		return sceMcResNoEntry;

	fd = 0;
	do {
		fh = (struct MCFHandle *)&mcio_fdhandles[fd];
		if (fh->status == 0)
			break;
	} while (++fd < MAX_FDHANDLES);

	if (fd == MAX_FDHANDLES)
		return sceMcResUpLimitHandle;

	fh = (struct MCFHandle *)&mcio_fdhandles[fd];

	memset((void *)fh, 0, sizeof(struct MCFHandle));

	if ((flags & (sceMcFileCreateFile | sceMcFileCreateDir)) == 0)
		cacheDir.maxent = -1;
	else
		cacheDir.maxent = 0;

	fse1 = NULL;
	r = Card_CacheDirEntry(filename, &cacheDir, &fse1, 1);
	if (r < 0)
		return r;

	if (fse1) {
		memcpy((void *)&mcio_dircache[1], (void *)fse1, sizeof(struct MCFsEntry));

		uint16_t mode = read_le_uint16((uint8_t *)&fse1->mode);
		if ((flags == 0) && ((mode & sceMcFileAttrExists) == 0))
			r = 1;
	}

	if (r == 2)
		return sceMcResNoEntry;

	if (r == 3)
		return sceMcResDeniedPermit;

	if ((r == 0) && ((flags & sceMcFileCreateDir) != 0))
		return sceMcResNoEntry;

	if ((r == 1) && ((flags & (sceMcFileCreateFile | sceMcFileCreateDir)) == 0))
		return sceMcResNoEntry;

	rdflag = flags & sceMcFileAttrReadable;
	wrflag = flags & sceMcFileAttrWriteable;
	fh->freeclink = -1;
	fh->clink = -1;
	fh->clust_offset = 0;
	fh->filesize = 0;
	fh->position = 0;
	fh->unknown2 = 0;
	fh->rdflag = rdflag;
	fh->wrflag = wrflag;
	fh->unknown1 = 0;
	fh->cluster = cacheDir.cluster;
	fh->fsindex = cacheDir.fsindex;

	if (r == 0) {

		if ((wrflag != 0) && ((mcio_dircache[1].mode & sceMcFileAttrWriteable) == 0))
			return sceMcResDeniedPermit;

		r = Card_ReadDirEntry(cacheDir.cluster, 0, &fse2);
		if (r != sceMcResSucceed)
			return r;

		fh->parent_cluster = read_le_uint32((uint8_t *)&fse2->cluster);
		fh->parent_fsindex = read_le_uint32((uint8_t *)&fse2->dir_entry);

		if ((mcio_dircache[1].mode & sceMcFileAttrSubdir) != 0) {
			if ((mcio_dircache[1].mode & sceMcFileAttrReadable) == 0)
				return sceMcResDeniedPermit;

			if ((flags & sceMcFileAttrSubdir) == 0)
				return sceMcResNotFile;

			fh->freeclink = mcio_dircache[1].cluster;
			fh->rdflag = 0;
			fh->wrflag = 0;
			fh->unknown1 = 0;
			fh->drdflag = 1;
			fh->status = 1;
			fh->filesize = mcio_dircache[1].length;
			fh->clink = fh->freeclink;

			return fd;
		}

		if ((flags & sceMcFileAttrWriteable) != 0) {
			i = 0;
			do {
				fh2 = (struct MCFHandle *)&mcio_fdhandles[i];

				if ((fh2->status == 0) \
					|| (fh2->cluster != cacheDir.cluster) || (fh2->fsindex != cacheDir.fsindex))
					continue;

				if (fh2->wrflag != 0)
					return sceMcResDeniedPermit;

			} while (++i < MAX_FDHANDLES);
		}

		if ((flags & sceMcFileCreateFile) != 0) {
			r = Card_SetDirEntryState(cacheDir.cluster, cacheDir.fsindex, 0);
			Card_FlushMCCache();

			if (r != sceMcResSucceed)
				return r;

			if (cacheDir.fsindex < cacheDir.maxent)
				cacheDir.maxent = cacheDir.fsindex;
		}
		else {
			fh->freeclink = mcio_dircache[1].cluster;
			fh->filesize = mcio_dircache[1].length;
			fh->clink = fh->freeclink;

			if (fh->rdflag != 0)
				fh->rdflag = (*((uint8_t *)&mcio_dircache[1].mode)) & sceMcFileAttrReadable;
			else
				fh->rdflag = 0;

			if (fh->wrflag != 0)
				fh->wrflag = (mcio_dircache[1].mode >> 1) & sceMcFileAttrReadable;
			else
				fh->wrflag = 0;

			fh->status = 1;

			return fd;
		}
	}
	else {
		fh->parent_cluster = cacheDir.cluster;
		fh->parent_fsindex = cacheDir.fsindex;
	}

	r = Card_ReadDirEntry(fh->parent_cluster, fh->parent_fsindex, &fse1);
	if (r != sceMcResSucceed)
		return r;

	memcpy((void *)&mcio_dircache[2], (void *)fse1, sizeof(struct MCFsEntry));

	i = -1;
	if (mcio_dircache[2].length == cacheDir.maxent) {

		int32_t cluster_size = (int32_t)read_le_uint32((uint8_t *)&mcdi->cluster_size);

		fsindex = mcio_dircache[2].length / (cluster_size >> 9);
		fsoffset = mcio_dircache[2].length % (cluster_size >> 9);

		if (fsoffset == 0) {
			fat_index = mcio_dircache[2].cluster;
			i = fsindex;

			if ((mcio_dircache[2].cluster == 0) && (i >= 2)) {
				if (read_le_uint32((uint8_t *)&mcio_fatcache.entry[i - 1]) >= 0) {
					fat_index = read_le_uint32((uint8_t *)&mcio_fatcache.entry[i - 1]);
					i = 1;
				}
			}
			i--;

			if (i != -1) {

				do {
					r = Card_GetFatEntry(fat_index, &fat_entry);
					if (r != sceMcResSucceed)
						return r;

					if (fat_entry >= -1) {
						r = Card_FindFree(1);
						if (r < 0)
							return r;

						fat_entry = r;
						mce = *pmcio_mccache;

						fat_entry |= 0x80000000;

						r = Card_SetFatEntry(fat_index, fat_entry);
						if (r != sceMcResSucceed)
							return r;

						Card_AddCacheEntry(mce);
					}
					i--;
					fat_index = fat_entry & 0x7fffffff;

				} while (i != -1);
			}
		}

		r = Card_FlushMCCache();
		if (r != sceMcResSucceed)
			return r;

		i = -1;

		mcio_dircache[2].length++;
	}

	do {
		p = (char *)(filename + i + 1);
		pos = i + 1;
		r = mcio_chrpos(p, '/');
		if (r < 0)
			break;
		i = pos + r;
	} while (1);

	p = (char *)(filename + pos);

	mcfree = 0;

	if ((flags & sceMcFileCreateDir) != 0) {
		r = Card_FindFree(1);
		if (r < 0)
			return r;
		mcfree = r;
	}

	mce = *pmcio_mccache;

	mcio_getmcrtime(&mcio_dircache[2].modified);

	r = Card_ReadDirEntry(mcio_dircache[2].cluster, cacheDir.maxent, &fse2);
	if (r != sceMcResSucceed)
		return r;

	memset((void *)fse2, 0, sizeof(struct MCFsEntry));

	{	/* names can be up to 32 characters; the old code measured a pointer (8 bytes) and cut them short */
		size_t namelen = strlen(p);
		if (namelen > sizeof(fse2->name))
			namelen = sizeof(fse2->name);
		memcpy(fse2->name, p, namelen);	/* fse2 was zeroed above */
	}

	uint64_t modified = read_le_uint64((uint8_t *)&mcio_dircache[2].modified);
	append_le_uint64((uint8_t *)&fse2->created, modified);
	append_le_uint64((uint8_t *)&fse2->modified, modified);

	struct MCCacheEntry *mce_1st = (struct MCCacheEntry *)*pmcio_mccache;
	mce_1st->wr_flag = -1;

	Card_AddCacheEntry(mce);

	if ((flags & sceMcFileCreateDir) != 0) {

		uint16_t fmode = ((flags & sceMcFileAttrHidden) | sceMcFileAttrReadable | sceMcFileAttrWriteable \
			| sceMcFileAttrExecutable | sceMcFileAttrSubdir | sceMcFile0400 | sceMcFileAttrExists) /* 0x8427 */
			| (flags & (sceMcFileAttrPS1 | sceMcFileAttrPDAExec));

		append_le_uint16((uint8_t *)&fse2->mode, fmode);
		append_le_uint32((uint8_t *)&fse2->cluster, mcfree);
		append_le_uint32((uint8_t *)&fse2->length, 2);

		r = Card_CreateDirEntry(mcio_dircache[2].cluster, cacheDir.maxent, mcfree, (struct sceMcStDateTime *)&fse2->created);
		if (r != sceMcResSucceed)
			return -46;

		r = Card_ReadDirEntry(fh->parent_cluster, fh->parent_fsindex, &fse1);
		if (r != sceMcResSucceed)
			return r;

		memcpy((void *)fse1, (void *)&mcio_dircache[2], sizeof(struct MCFsEntry));

		mce_1st = (struct MCCacheEntry *)*pmcio_mccache;
		mce_1st->wr_flag = -1;

		r = Card_FlushMCCache();
		if (r != sceMcResSucceed)
			return r;

		return sceMcResSucceed;
	}
	else {
		uint16_t fmode = ((flags & sceMcFileAttrHidden) | sceMcFileAttrReadable | sceMcFileAttrWriteable \
			| sceMcFileAttrExecutable | sceMcFileAttrFile | sceMcFile0400 | sceMcFileAttrExists) /* 0x8417 */
			| (flags & (sceMcFileAttrPS1 | sceMcFileAttrPDAExec));

		append_le_uint16((uint8_t *)&fse2->mode, fmode);
		append_le_uint32((uint8_t *)&fse2->cluster, -1);
		fh->cluster = mcio_dircache[2].cluster;
		fh->status = 1;
		fh->fsindex = cacheDir.maxent;

		r = Card_ReadDirEntry(fh->parent_cluster, fh->parent_fsindex, &fse1);
		if (r != sceMcResSucceed)
			return r;

		memcpy((void *)fse1, (void *)&mcio_dircache[2], sizeof(struct MCFsEntry));

		mce_1st = (struct MCCacheEntry *)*pmcio_mccache;
		mce_1st->wr_flag = -1;

		r = Card_FlushMCCache();
		if (r != sceMcResSucceed)
			return r;
	}

	return fd;
}

static int Card_FileClose(int fd)
{
	register int r;
	uint16_t fmode;
	struct MCFHandle *fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	struct MCFsEntry *fse1, *fse2;

	r = Card_ReadDirEntry(fh->cluster, fh->fsindex, &fse1);
	if (r != sceMcResSucceed)
		return r;

	uint16_t mode = read_le_uint16((uint8_t *)&fse1->mode);
	if (fh->unknown2 == 0)
		fmode = mode | sceMcFileAttrClosed;
	else
		fmode = mode & 0xff7f;
	append_le_uint16((uint8_t *)&fse1->mode, fmode);

	mcio_getmcrtime(&fse1->modified);

	append_le_uint32((uint8_t *)&fse1->cluster, fh->freeclink);
	append_le_uint32((uint8_t *)&fse1->length, fh->filesize);

	struct MCCacheEntry *mce = (struct MCCacheEntry *)*pmcio_mccache;
	mce->wr_flag = -1;

	append_le_uint64((uint8_t *)&mcio_fsmodtime, read_le_uint64((uint8_t *)&fse1->modified));

	r = Card_ReadDirEntry(fh->parent_cluster, fh->parent_fsindex, &fse2);
	if (r != sceMcResSucceed)
		return r;

	append_le_uint64((uint8_t *)&fse2->modified, read_le_uint64((uint8_t *)&mcio_fsmodtime));

	mce = (struct MCCacheEntry *)*pmcio_mccache;
	mce->wr_flag = -1;

	return sceMcResSucceed;
}

static int Card_FileRead(int fd, void *buffer, int nbyte)
{
	register int r;
	int32_t temp, rpos, size, offset;
	struct MCFHandle *fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCCacheEntry *mce;

	if (fh->position < fh->filesize) {

		temp = fh->filesize - fh->position;
		if (nbyte > temp)
			nbyte = temp;

		rpos = 0;
		if (nbyte > 0) {

			do {
				int32_t cluster_size = (int32_t)read_le_uint32((uint8_t *)&mcdi->cluster_size);
				offset = fh->position % cluster_size;  /* file pointer offset % cluster size */
				temp = cluster_size - offset;
				if (temp < nbyte)
					size = temp;
				else
					size = nbyte;

				r = Card_FatRSeek(fd);

				if (r <= 0)
					return r;

				r = Card_ReadCluster(r, &mce);
				if (r != sceMcResSucceed)
					return r;

				uint8_t *p = (uint8_t *)buffer;
				memcpy(&p[rpos], &mce->cl_data[offset], size);

				rpos += size;
				mce->rd_flag = 1;
				nbyte -= size;
				fh->position += size;

			} while (nbyte);
		}
		return rpos;
	}

	return 0;
}

static int Card_FileWrite(int fd, void *buffer, int nbyte)
{
	register int r, r2;
	int32_t wpos, size, offset;
	struct MCFHandle *fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	struct MCCacheEntry *mce;

	if (nbyte) {
		if (fh->unknown2 == 0) {
			fh->unknown2 = 1;
			r = Card_FileClose(fd);
			if (r != sceMcResSucceed)
				return r;
			r = Card_FlushMCCache();
			if (r != sceMcResSucceed)
				return r;
		}
	}

	wpos = 0;
	if (nbyte) {
		do {
			r = Card_FatRSeek(fd);
			if (r == sceMcResFullDevice) {

				r2 = Card_FatWSeek(fd);
				if (r2 == r)
					return sceMcResFullDevice;

				if (r2 != sceMcResSucceed)
					return r2;

				r = Card_FatRSeek(fd);
			}
			else {
				if (r < 0)
					return r;
			}

			r = Card_ReadCluster(r, &mce);
			if (r != sceMcResSucceed)
				return r;

			mce->rd_flag = 1;

			uint32_t cluster_size = read_le_uint32((uint8_t *)&mcdi->cluster_size);

			offset = fh->position % cluster_size; /* file pointer offset % cluster size */
			r2 = cluster_size - offset;
			if (r2 < nbyte)
				size = r2;
			else
				size = nbyte;

			memcpy((void *)(mce->cl_data + offset), (void *)((uint8_t *)buffer + wpos), size);

			mce->wr_flag = 1;

			r = fh->position + size;
			fh->position += size;

			if (r < fh->filesize)
				r = fh->filesize;

			fh->filesize = r;

			nbyte -= size;
			wpos += size;

		} while (nbyte);
	}

	r = Card_FileClose(fd);
	if (r != sceMcResSucceed)
		return r;

	return wpos;
}


int mcio_init(void)
{
	int r;

	Card_InitCache();

	r = mcio_mcDetect();
	if (r == sceMcResChangedCard)
		return sceMcResSucceed;

	return r;
}

int mcio_mcDetect(void)
{
	register int r = 0;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	if ((mcdi->cardtype == sceMcTypeNoCard) || (mcdi->cardtype == sceMcTypePS2)) {
		r = Card_Probe();
		if (!(r < -9)) {
			mcdi->cardtype = sceMcTypePS2;
			return r;
		}
	}

	mcdi->cardtype = 0;
	append_le_uint32((uint8_t *)&mcdi->cardform, 0);
	Card_InvFileHandles();
	Card_ClearCache();

	return r;
}

int mcio_mcOpen(char *filename, int flag)
{
	register int r;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	if (read_le_uint32((uint8_t *)&mcdi->cardform) == sceMcResNoFormat)
		return sceMcResNoFormat;

	r = Card_FileOpen(filename, flag);
	if (r < -9) {
		Card_InvFileHandles();
		Card_ClearCache();
	}

	return r;
}

int mcio_mcClose(int fd)
{
	register int r;
	struct MCFHandle *fh;

	if (!(fd < MAX_FDHANDLES))
		return sceMcResDeniedPermit;

	fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	if (!fh->status)
		return sceMcResDeniedPermit;

	fh->status = 0;
	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	r = Card_FlushMCCache();
	if (r < -9) {
		Card_InvFileHandles();
		Card_ClearCache();
	}

	if (r != sceMcResSucceed)
		return r;

	if (fh->unknown2 != 0) {
		fh->unknown2 = 0;
		r = Card_FileClose(fd);
		if (r < -9) {
			Card_InvFileHandles();
			Card_ClearCache();
		}

		if (r != sceMcResSucceed)
			return r;
	}

	r = Card_FlushMCCache();
	if (r < -9) {
		Card_InvFileHandles();
		Card_ClearCache();
	}

	return r;
}

int mcio_mcRead(int fd, void *buf, int length)
{
	register int r;
	struct MCFHandle *fh;

	if (!(fd < MAX_FDHANDLES))
		return sceMcResDeniedPermit;

	fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	if (!fh->status)
		return sceMcResDeniedPermit;

	if (!fh->rdflag)
		return sceMcResDeniedPermit;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	r = Card_FileRead(fd, buf, length);
	if (r < 0) {
		fh->status = 0;
	}

	if (r < -9) {
		Card_InvFileHandles();
		Card_ClearCache();
	}

	return r;
}

int mcio_mcWrite(int fd, void *buf, int length)
{
	register int r;
	struct MCFHandle *fh;

	if (!(fd < MAX_FDHANDLES))
		return sceMcResDeniedPermit;

	fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	if (!fh->status)
		return sceMcResDeniedPermit;

	if (!fh->wrflag)
		return sceMcResDeniedPermit;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	r = Card_FileWrite(fd, buf, length);
	if (r < 0)
		fh->status = 0;

	if (r < -9) {
		Card_InvFileHandles();
		Card_ClearCache();
	}

	return r;
}

int mcio_mcSeek(int fd, int offset, int origin)
{
	register int r;
	struct MCFHandle *fh;

	if (!(fd < MAX_FDHANDLES))
		return sceMcResDeniedPermit;

	fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	if (!fh->status)
		return sceMcResDeniedPermit;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	switch (origin) {
	default:
	case SEEK_CUR:
		r = fh->position + offset;
		break;
	case SEEK_SET:
		r = offset;
		break;
	case SEEK_END:
		r = fh->filesize + offset;
		break;
	}

	return fh->position = (r < 0) ? 0 : r;
}

int mcio_mcCreateCrossLinkedFile(char *real_filepath, char *dummy_filepath)
{
	int r, fd;
	struct MCFsEntry *pfse;
	struct MCCacheEntry *pmce;

	fd = mcio_mcOpen(real_filepath, sceMcFileAttrFile | sceMcFileAttrReadable);
	if (fd < 0)
		return fd;

	struct MCFHandle *fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	if (fh->drdflag) {
		mcio_mcClose(fd);
		return sceMcResNotFile;
	}

	r = Card_ReadDirEntry(fh->cluster, fh->fsindex, &pfse);
	if (r < 0) {
		mcio_mcClose(fd);
		return r;
	}

	int32_t real_file_cluster = read_le_uint32((uint8_t *)&pfse->cluster);
	int32_t real_file_length = read_le_uint32((uint8_t *)&pfse->length);

	mcio_mcClose(fd);

	fd = mcio_mcOpen(dummy_filepath, sceMcFileAttrWriteable | sceMcFileCreateFile | sceMcFileAttrFile);
	if (fd < 0)
		return fd;

	fh = (struct MCFHandle *)&mcio_fdhandles[fd];

	r = Card_ReadDirEntry(fh->cluster, fh->fsindex, &pfse);
	if (r < 0) {
		mcio_mcClose(fd);
		return r;
	}

	char dummy_filename[33];
	strncpy_s(dummy_filename, sizeof(dummy_filename), pfse->name, 32);

	int32_t cluster = Card_GetDirEntryCluster(fh->cluster, fh->fsindex);
	if (r < 0) {
		mcio_mcClose(fd);
		return r;
	}

	mcio_mcClose(fd);

	r = Card_ReadCluster(cluster, &pmce);
	if (r < 0)
		return r;

	struct MCFsEntry *fse = (struct MCFsEntry *)pmce->cl_data;
	if (strcmp(dummy_filename, fse->name))
		fse++;
	if (strcmp(dummy_filename, fse->name))
		return r;

	append_le_uint32((uint8_t *)&fse->cluster, real_file_cluster);
	append_le_uint32((uint8_t *)&fse->length, real_file_length);

	pmce->wr_flag = 1;

	r = Card_FlushMCCache();
	if (r != sceMcResSucceed)
		return r;

	return r;
}

int mcio_mcDopen(char *dirname)
{
	register int r;

	r = mcio_mcOpen(dirname, sceMcFileAttrSubdir);
	if (r >= 0) {
		struct MCFHandle *fh = (struct MCFHandle *)&mcio_fdhandles[r];
		if (!fh->drdflag) {
			mcio_mcClose(r);
			return sceMcResNotDir;
		}
	}

	return r;
}

int mcio_mcDclose(int fd)
{
	register int r;

	r = mcio_mcClose(fd);

	return r;
}

int mcio_mcDread(int fd, struct io_dirent *dirent)
{
	register int r;
	struct MCFHandle *fh = (struct MCFHandle *)&mcio_fdhandles[fd];
	struct MCFsEntry *fse;
	uint16_t mode;

	if (fh->position >= fh->filesize)
		return 0;

	do {
		r = Card_ReadDirEntry(fh->freeclink, fh->position, &fse);
		if (r != sceMcResSucceed)
			return r;

		mode = read_le_uint16((uint8_t *)&fse->mode);
		if (mode & sceMcFileAttrExists)
			break;

		fh->position++;
	} while (fh->position < fh->filesize);

	if (fh->position >= fh->filesize)
		return 0;

	fh->position++;
	memset((void *)dirent, 0, sizeof(struct io_dirent));
	strcpy_s(dirent->name, fse->name);
	dirent->name[32] = 0;

	if (mode & sceMcFileAttrReadable)
		dirent->stat.mode |= sceMcFileAttrReadable;
	if (mode & sceMcFileAttrWriteable)
		dirent->stat.mode |= sceMcFileAttrWriteable;
	if (mode & sceMcFileAttrExecutable)
		dirent->stat.mode |= sceMcFileAttrExecutable;
	if (mode & sceMcFileAttrPS1)
		dirent->stat.mode |= sceMcFileAttrPS1;
	if (mode & sceMcFileAttrPDAExec)
		dirent->stat.mode |= sceMcFileAttrPDAExec;
	if (mode & sceMcFileAttrDupProhibit)
		dirent->stat.mode |= sceMcFileAttrDupProhibit;
	if (mode & sceMcFileAttrSubdir)
		dirent->stat.mode |= sceMcFileAttrSubdir;
	else
		dirent->stat.mode |= sceMcFileAttrFile;

	dirent->stat.attr = read_le_uint32((uint8_t *)&fse->attr);
	dirent->stat.size = read_le_uint32((uint8_t *)&fse->length);

	dirent->stat.ctime.Resv2 = fse->created.Resv2;
	dirent->stat.ctime.Sec = fse->created.Sec;
	dirent->stat.ctime.Min = fse->created.Min;
	dirent->stat.ctime.Hour = fse->created.Hour;
	dirent->stat.ctime.Day = fse->created.Day;
	dirent->stat.ctime.Month = fse->created.Month;
	dirent->stat.ctime.Year = read_le_uint16((uint8_t *)&fse->created.Year);

	dirent->stat.mtime.Resv2 = fse->modified.Resv2;
	dirent->stat.mtime.Sec = fse->modified.Sec;
	dirent->stat.mtime.Min = fse->modified.Min;
	dirent->stat.mtime.Hour = fse->modified.Hour;
	dirent->stat.mtime.Day = fse->modified.Day;
	dirent->stat.mtime.Month = fse->modified.Month;
	dirent->stat.mtime.Year = read_le_uint16((uint8_t *)&fse->modified.Year);

	return 1;
}

int mcio_mcMkDir(char *dirname)
{
	return mcio_mcOpen(dirname, 0x40);
}

int mcio_mcGetInfo(int *pagesize, int *blocksize, int *cardsize, int *cardflags)
{
	register int r;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	uint8_t _cardflags;
	uint16_t _pagesize, _blocksize;
	int32_t _cardsize;
	if (Card_GetSpecs(&_pagesize, &_blocksize, &_cardsize, &_cardflags) != sceMcResSucceed)
		return r;

	*pagesize = (int)_pagesize;
	*blocksize = (int)_blocksize;
	*cardsize = (int)_cardsize * _pagesize;
	*cardflags = (int)_cardflags;

	return 0;
}

/*
 * mcio_mcGetRawInfo: get the physical card geometry WITHOUT requiring a valid
 * PS2 file system. mcio_mcGetInfo() fails on unformatted/corrupted cards, which
 * made it impossible to dump or rewrite such a card.
 */
int mcio_mcGetRawInfo(int *pagesize, int *blocksize, int *cardsize, int *cardflags)
{
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;

	/* Always run the full handshake. Card_Probe() skips authentication when the
	 * card does not report itself as 'changed', which some third-party cards never
	 * do, leaving them unauthenticated and ignoring all later commands. */
	CardAuth_Reset();
	Card_Authentificate();
	Card_Validate();
	Card_ClearCache();
	Card_SetTerminationCode();

	if (Card_SetDeviceSpecs() != sceMcResSucceed)
		return sceMcResFailDetect;

	uint8_t _cardflags;
	uint16_t _pagesize, _blocksize;
	int32_t _cardsize;
	if (Card_GetSpecs(&_pagesize, &_blocksize, &_cardsize, &_cardflags) != sceMcResSucceed)
		return sceMcResFailDetect;

	*pagesize = (int)_pagesize;
	*blocksize = (int)_blocksize;
	*cardsize = (int)_cardsize * _pagesize;
	*cardflags = (int)_cardflags;

	mcdi->cardtype = sceMcTypePS2;
	return 0;
}

/*
 * mcio_mcDiagnose: run each step of the card handshake separately and report
 * the result of every step, to find where communication with a card fails.
 */
int mcio_mcDiagnose(char *out, int outsize)
{
	int rChanged = Card_Changed();
	int rReset = CardAuth_Reset();
	int rAuth = Card_Authentificate();
	int rValidate = Card_Validate();
	int rTerm = Card_SetTerminationCode();

	uint8_t flags = 0;
	uint16_t pagesize = 0, blocksize = 0;
	int32_t cardsize = 0;
	int rSpecs = Card_GetSpecs(&pagesize, &blocksize, &cardsize, &flags);

	snprintf(out, outsize,
		"Changed=%d Reset=%d Auth=%d Validate=%d Term=%d Specs=%d\n"
		"page=%u block=%u pages=%d flags=0x%02X",
		rChanged, rReset, rAuth, rValidate, rTerm, rSpecs,
		(unsigned)pagesize, (unsigned)blocksize, (int)cardsize, (unsigned)flags);
	return rSpecs;
}

/*
 * mcio_mcPing: send one simple command to the card and report what came back.
 * Returns 0 if the card answered with a valid reply header.
 */
int mcio_mcPing(char *out, int outsize)
{
	memset((void *)&iodata->mc_data, 0, 4);
	iodata->mc_data[0] = 0x81;
	iodata->mc_data[1] = 0x11;
	iodata->mc_data_len = 4;
	append_le_uint16((uint8_t *)&iodata->dev_data, 0x42aa);
	int w = usbd_bulk_write((uint8_t *)iodata, iodata->mc_data_len + USBIO_DATA_HDRLEN);
	int rd = usbd_bulk_read((uint8_t *)iodata, sizeof(usbio_buf));
	uint16_t hdr = read_le_uint16((uint8_t *)&iodata->dev_data);

	snprintf(out, outsize,
		"sent=%d bytes, received=%d bytes, reply=0x%04X, data=%02X %02X %02X %02X",
		w, rd, (unsigned)hdr,
		iodata->mc_data[0], iodata->mc_data[1], iodata->mc_data[2], iodata->mc_data[3]);

	if (rd <= 0 || hdr != UINT16_C(0x5a55))
		return -1;
	return 0;
}

/*
 * mcio_mcCalcPageEcc: compute the spare-area ECC for one page exactly as the
 * card driver does (3 bytes per 128 data bytes), padding the rest with zeros.
 */
void mcio_mcCalcPageEcc(uint8_t *pagebuf, uint8_t *sparebuf, int pagesize)
{
	int sparesize = pagesize >> 5;
	int chunks = pagesize >> 7;
	memset(sparebuf, 0, sparesize);
	for (int i = 0; i < chunks; i++)
		Card_DataChecksum(pagebuf + (i * 128), sparebuf + (i * 3));
}

/*
 * mcio_mcTestBlock: check that a block of the card can be erased and written.
 * Erases it, writes every bit of every page, reads it all back, then erases it
 * again and checks the first page came back erased. Returns 1 if good, 0 if bad.
 */
static int mcio_mcTestBlock(int32_t block)
{
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);
	int32_t sparesize = pagesize >> 5;
	uint8_t erase_byte = (mcdi->cardflags & CF_ERASE_ZEROES) ? 0x00 : 0xFF;
	static uint8_t wpage[1024], wspare[32], rpage[1024], rspare[32];
	int i, attempt;

	int eccbytes = (pagesize >> 7) * 3;	/* the spare bytes Sony's driver uses */
	(void)sparesize;
	for (attempt = 0; attempt < 3; attempt++) {	/* more tries, so a USB hiccup isn't mistaken for damage */
		int good = 1;
		if (attempt == 2) {	/* last try: a fresh handshake first */
			CardAuth_Reset();
			Card_Authentificate();
			Card_Validate();
			Card_SetTerminationCode();
		}
		if (Card_EraseBlock(block, NULL, NULL) != sceMcResSucceed)
			good = 0;

		/* program every bit, with matching ECC in the spare area */
		memset(wpage, ~erase_byte, pagesize);
		mcio_mcCalcPageEcc(wpage, wspare, pagesize);
		for (i = 0; good && i < blocksize; i++) {
			if (Card_WritePageData(block * blocksize + i, wpage, wspare) != sceMcResSucceed)
				good = 0;
		}
		for (i = 0; good && i < blocksize; i++) {
			if (Card_ReadPageData(block * blocksize + i, rpage, rspare) != sceMcResSucceed
				|| memcmp(rpage, wpage, pagesize) != 0
				|| ((mcdi->cardflags & CF_USE_ECC) && memcmp(rspare, wspare, eccbytes) != 0))
				good = 0;
		}

		/* erase again: every bit must come back */
		if (good && Card_EraseBlock(block, NULL, NULL) != sceMcResSucceed)
			good = 0;
		for (i = 0; good && i < blocksize; i++) {
			if (Card_ReadPageData(block * blocksize + i, rpage, rspare) != sceMcResSucceed)
				good = 0;
			for (int j = 0; good && j < pagesize; j++)
				if (rpage[j] != erase_byte)
					good = 0;
		}

		if (good)
			return 1;
	}
	Card_EraseBlock(block, NULL, NULL);
	return 0;
}

/* the first page of each block gets "this is block N" during a full format, to
 * catch cards that are smaller than they claim and wrap around */
static void mcio_sigPage(int32_t block, uint8_t *page, uint8_t *spare, int pagesize, uint8_t erase_byte)
{
	memset(page, erase_byte, pagesize);
	memcpy(page, "AnthonyPS2 block", 16);
	append_le_uint32(page + 16, (uint32_t)block);
	append_le_uint32(page + 20, ~(uint32_t)block);
	mcio_mcCalcPageEcc(page, spare, pagesize);
}

static int mcio_fmt_blocks = 0, mcio_fmt_limit = 0, mcio_fmt_real_blocks = 0;

/* details of the last format: blocks on the card, how many damaged blocks it
 * may have, and (if it wraps around) how many blocks it really has */
void mcio_mcFormatInfo(int *blocks, int *badLimit, int *realBlocks)
{
	if (blocks)
		*blocks = mcio_fmt_blocks;
	if (badLimit)
		*badLimit = mcio_fmt_limit;
	if (realBlocks)
		*realBlocks = mcio_fmt_real_blocks;
}

/*
 * mcio_mcFormatCard: format a PS2 memory card the way a PS2 does (Sony's own
 * formatting logic), whether or not it is formatted, corrupted, or holds a
 * restored image from another card.
 *   fullTest: 1 = first test every block for damage and keep saves off any
 *             damaged block (slower); 0 = quick format, like a PS2.
 *   progress: optional, called as progress(stage, done, total):
 *             stage 1 = testing blocks, stage 2 = writing the file system.
 *   badBlocks / badCount: optional, the damaged blocks found (up to 32).
 * Returns 0 on success, or a negative error code.
 */
int mcio_mcFormatCard(int fullTest, void (*progress)(int stage, int done, int total), int *badBlocks, int *badCount)
{
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	std::vector<int32_t> oldbad;
	std::vector<int32_t> found;
	int i, r;
	uint32_t old_cpb = 0, old_cpc = 0;

	if (badCount)
		*badCount = 0;
	mcio_fmt_blocks = mcio_fmt_limit = mcio_fmt_real_blocks = 0;

	/* full handshake, also for cards that only answer after it */
	CardAuth_Reset();
	Card_Authentificate();
	Card_Validate();
	Card_ClearCache();
	Card_SetTerminationCode();

	/* read the old superblock, only to keep the list of damaged blocks a PS2 recorded */
	r = Card_SetDeviceInfo();
	if (r == sceMcResFailSetDeviceSpecs)
		return sceMcResFailDetect;
	if (r == sceMcResSucceed) {
		old_cpb = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
		old_cpc = read_le_uint32((uint8_t *)&mcdi->clusters_per_card);
		for (i = 0; i < 32; i++) {
			int32_t b = (int32_t)read_le_uint32((uint8_t *)&mcdi->bad_block_list[i]);
			if (b < 0)
				break;
			oldbad.push_back(b);
		}
		/* a full format marks every damaged block in the file table (the header's
		 * list holds only 32): a quick format reads them back from there, so the
		 * full test is only needed once per card */
		if (!fullTest && old_cpb > 0) {
			uint32_t alloc_offset = read_le_uint32((uint8_t *)&mcdi->alloc_offset);
			uint32_t alloc_end = read_le_uint32((uint8_t *)&mcdi->alloc_end);
			if (alloc_offset < old_cpc && alloc_end <= old_cpc) {
				int32_t last = -1;
				for (uint32_t k = 0; k < alloc_end; k++) {
					int32_t e;
					if (Card_GetFatEntry((int32_t)k, &e) != sceMcResSucceed)
						break;	/* unreadable: keep what we have */
					int32_t b = (int32_t)((k + alloc_offset) / old_cpb);
					if ((uint32_t)e == 0xfffffffd && b != last) {
						oldbad.push_back(b);
						last = b;
					}
				}
			}
		}
		Card_ClearCache();
	}

	/* take the geometry from the card itself, never from an old superblock
	 * (a restored image may describe a different card) */
	memset((void *)mcdi, 0, sizeof(struct MCDevInfo));
	if (Card_SetDeviceSpecs() != sceMcResSucceed)
		return sceMcResFailDetect;

	uint16_t pagesize = read_le_uint16((uint8_t *)&mcdi->pagesize);
	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);
	uint32_t clusters_per_card = read_le_uint32((uint8_t *)&mcdi->clusters_per_card);
	uint32_t clusters_per_block = read_le_uint32((uint8_t *)&mcdi->clusters_per_block);
	if (pagesize == 0 || pagesize > 1024 || (MCIO_CLUSTERSIZE % pagesize) != 0 || blocksize == 0 || blocksize > 32
		|| clusters_per_block == 0 || clusters_per_card < clusters_per_block * 4)
		return MCIO_FMT_BAD_GEOMETRY;
	int32_t blocks = clusters_per_card / clusters_per_block;
	uint8_t erase_byte = (mcdi->cardflags & CF_ERASE_ZEROES) ? 0x00 : 0xFF;

	/* flash chips may ship with up to about 2% bad blocks; the header's list
	 * holds 32, and every damaged block is also marked in the file table */
	std::vector<uint8_t> fmt_known(blocks, 0);	/* 1 = tested good in this format, 2 = damaged */
	int limit = blocks / 50;
	if (limit < 16)
		limit = 16;
	mcio_fmt_blocks = blocks;
	mcio_fmt_limit = limit;

	/* a full format tests every block; a quick one keeps the old list, as a PS2 does */
	if (fullTest) {
		static uint8_t sig[1024], sigspare[32], rpage[1024], rspare[32];
		std::vector<uint8_t> isbad(blocks, 0);
		for (i = 0; i < blocks; i++) {
			if (!mcio_mcTestBlock(i)) {
				found.push_back(i);
				isbad[i] = 1;
				if (i == 0 || (int)found.size() > limit)
					break;	/* the card can't be used, no point testing the rest */
			}
			else {
				mcio_sigPage(i, sig, sigspare, pagesize, erase_byte);
				Card_WritePageData(i * blocksize, sig, sigspare);
				fmt_known[i] = 1;
			}
			if (progress)
				progress(1, i + 1, blocks);
		}
		/* read every block's "this is block N" back: a card that is really smaller
		 * wraps around, so a later block's write lands on an earlier block */
		if (!found.empty() && (found[0] == 0 || (int)found.size() > limit)) {
			/* already decided */
		}
		else {
			for (i = 0; i < blocks; i++) {
				if (progress && (i % 64 == 0 || i == blocks - 1))
					progress(3, i + 1, blocks);
				if (isbad[i])
					continue;
				if (Card_ReadPageData(i * blocksize, rpage, rspare) != sceMcResSucceed)
					continue;	/* a read hiccup here isn't proof of anything */
				if (memcmp(rpage, "AnthonyPS2 block", 16) != 0)
					continue;
				int32_t says = (int32_t)read_le_uint32(rpage + 16);
				if (says != i && says > i && (uint32_t)says == ~read_le_uint32(rpage + 20)) {
					/* the smallest wrap distance is the real size (several copies can overlap) */
					if (mcio_fmt_real_blocks == 0 || says - i < mcio_fmt_real_blocks)
						mcio_fmt_real_blocks = says - i;
				}
			}
			if (mcio_fmt_real_blocks > 0)
				return MCIO_FMT_FAKE_SIZE;
		}
	}
	else if (old_cpb == clusters_per_block && old_cpc == clusters_per_card) {
		for (size_t k = 0; k < oldbad.size(); k++)
			if (oldbad[k] >= 0 && oldbad[k] < blocks)
				found.push_back(oldbad[k]);
	}

	std::sort(found.begin(), found.end());	/* lowest first: those matter most to the formatter */
	found.erase(std::unique(found.begin(), found.end()), found.end());
	int nfound = (int)found.size();
	if (badCount)
		*badCount = nfound;
	for (i = 0; badBlocks && i < nfound && i < 32; i++)
		badBlocks[i] = found[i];

	if (nfound > limit)
		return MCIO_FMT_TOO_MANY_BAD;
	for (i = 0; i < nfound; i++)
		if (found[i] == 0)
			return MCIO_FMT_BLOCK0_BAD;	/* the superblock must live in block 0 */

	/* hand the list to Sony's formatter as a version 1.2 card, so it is kept */
	for (i = 0; i < 32; i++)
		append_le_uint32((uint8_t *)&mcdi->bad_block_list[i], i < nfound ? (uint32_t)found[i] : 0xffffffff);
	memcpy((uint8_t *)mcdi->magic, SUPERBLOCK_MAGIC, sizeof(mcdi->magic));
	memset((uint8_t *)mcdi->version, 0, sizeof(mcdi->version));
	memcpy((uint8_t *)mcdi->version, SUPERBLOCK_VERSION, strlen(SUPERBLOCK_VERSION));
	append_le_uint32((uint8_t *)&mcdi->cardform, 1);
	mcdi->cardtype = sceMcTypePS2;

	if (progress)
		progress(2, 0, 1);
	Card_InitCache();
	Card_ClearCache();
	for (i = 0; i < nfound; i++)
		fmt_known[found[i]] = 2;
	mcio_fmt_known = &fmt_known;
	r = Card_Format();
	mcio_fmt_known = NULL;
	if (r != sceMcResSucceed) {
		if (progress)
			progress(2, 1, 1);
		return r;
	}

	/* Sony's formatter only looks at the first 16 damaged blocks of the list:
	 * mark every damaged block's clusters as damaged in the file table, so
	 * neither a PS2 nor AnthonyPS2 ever puts a save there */
	{
		uint32_t alloc_offset = read_le_uint32((uint8_t *)&mcdi->alloc_offset);
		uint32_t alloc_end = read_le_uint32((uint8_t *)&mcdi->alloc_end);
		for (i = 0; i < nfound; i++) {
			for (uint32_t c = (uint32_t)found[i] * clusters_per_block; c < (uint32_t)(found[i] + 1) * clusters_per_block; c++) {
				if (c < alloc_offset || c - alloc_offset >= alloc_end || c == alloc_offset)
					continue;	/* (never the root folder's first cluster) */
				r = Card_SetFatEntry((int32_t)(c - alloc_offset), (int32_t)0xfffffffd);
				if (r != sceMcResSucceed)
					return r;
			}
		}
		r = Card_FlushMCCache();
		if (progress)
			progress(2, 1, 1);
		if (r != sceMcResSucceed)
			return r;
	}

	/* read it back the way AnthonyPS2 and a PS2 detect a card */
	Card_ClearCache();
	r = Card_SetDeviceInfo();
	if (r != sceMcResSucceed)
		return r;
	return 0;
}

/* ===================================================================
 * Copying saves from a .ps2 card image onto a real card, one save at a
 * time, through the card's own file system (like a PS2 does). Damaged
 * blocks a format recorded are never used, and saves already on the
 * card are kept.
 * =================================================================== */

/* set a card file's or folder's mode, attributes and timestamps
 * (Sony's driver has McSetFileInfo for this; the port didn't include it) */
static int Card_SetEntryInfo(char *path, struct MCFsEntry *src)
{
	struct MCCacheDir cd;
	struct MCFsEntry *fse = NULL;
	int r;

	cd.maxent = -1;
	r = Card_CacheDirEntry(path, &cd, &fse, 1);
	if (r < 0)
		return r;
	if (r != 0 || fse == NULL)
		return sceMcResNoEntry;

	r = Card_ReadDirEntry(cd.cluster, cd.fsindex, &fse);
	if (r != sceMcResSucceed)
		return r;

	const uint16_t keep = sceMcFileAttrExists | sceMcFileAttrFile | sceMcFileAttrSubdir;
	uint16_t cur = read_le_uint16((uint8_t *)&fse->mode);
	uint16_t want = read_le_uint16((uint8_t *)&src->mode);
	append_le_uint16((uint8_t *)&fse->mode, (cur & keep) | (want & ~keep));
	memcpy(&fse->created, &src->created, sizeof(fse->created));
	memcpy(&fse->modified, &src->modified, sizeof(fse->modified));
	memcpy(&fse->attr, &src->attr, sizeof(fse->attr));

	struct MCCacheEntry *mce = (struct MCCacheEntry *)*pmcio_mccache;	/* the cluster just read */
	mce->wr_flag = -1;
	return Card_FlushMCCache();
}

/* --- reading a card image held in memory (pages + 16-byte spare areas) --- */
struct McImage {
	const uint8_t *img;
	uint64_t len;
	uint32_t pagesize, ppc, stride, clusters, alloc_offset, rootdir;
	uint32_t ifc[32];
};

static int img_open(struct McImage *im, const uint8_t *img, uint64_t len)
{
	if (len < 1024 || memcmp(img, SUPERBLOCK_MAGIC, 28) != 0)
		return -1;
	im->img = img;
	im->len = len;
	im->pagesize = read_le_uint16(img + 0x28);
	im->ppc = read_le_uint16(img + 0x2a);
	im->clusters = read_le_uint32(img + 0x30);
	im->alloc_offset = read_le_uint32(img + 0x34);
	im->rootdir = read_le_uint32(img + 0x3c);
	for (int i = 0; i < 32; i++)
		im->ifc[i] = read_le_uint32(img + 0x50 + i * 4);
	if (im->pagesize == 0 || im->pagesize > 1024 || im->ppc == 0 || im->pagesize * im->ppc != MCIO_CLUSTERSIZE)
		return -1;
	im->stride = im->pagesize + (im->pagesize >> 5);
	if ((uint64_t)im->clusters * im->ppc * im->stride > len)
		return -1;	/* the file is shorter than the card it describes */
	return 0;
}

static int img_read_cluster(struct McImage *im, uint32_t cluster, uint8_t *out)
{
	if (cluster >= im->clusters)
		return -1;
	for (uint32_t k = 0; k < im->ppc; k++) {
		uint64_t pos = ((uint64_t)cluster * im->ppc + k) * im->stride;
		memcpy(out + k * im->pagesize, im->img + pos, im->pagesize);
	}
	return 0;
}

static int img_fat(struct McImage *im, uint32_t rel, uint32_t *entry)
{
	static uint8_t buf[MCIO_CLUSTERSIZE];
	uint32_t per = MCIO_CLUSTERSIZE / 4;
	uint32_t fat_index = rel / per, ind = fat_index / per;
	if (ind >= 32 || img_read_cluster(im, im->ifc[ind], buf))
		return -1;
	uint32_t fatc = read_le_uint32(buf + (fat_index % per) * 4);
	if (img_read_cluster(im, fatc, buf))
		return -1;
	*entry = read_le_uint32(buf + (rel % per) * 4);
	return 0;
}

/* read nbytes from a chain of clusters starting at rel (relative to alloc_offset) */
static int img_read_chain(struct McImage *im, uint32_t rel, uint32_t nbytes, uint8_t *out)
{
	static uint8_t buf[MCIO_CLUSTERSIZE];
	uint32_t done = 0, steps = 0;
	while (done < nbytes) {
		if (steps++ > im->clusters || img_read_cluster(im, rel + im->alloc_offset, buf))
			return -1;
		uint32_t n = nbytes - done < MCIO_CLUSTERSIZE ? nbytes - done : MCIO_CLUSTERSIZE;
		memcpy(out + done, buf, n);
		done += n;
		if (done >= nbytes)
			break;
		uint32_t e;
		if (img_fat(im, rel, &e) || (e & 0x80000000) == 0 || e == 0xffffffff)
			return -1;	/* chain ends early or is broken */
		rel = e & 0x7fffffff;
	}
	return 0;
}

/* read the entries of a folder: its first cluster and number of entries */
static struct MCFsEntry *img_read_dir(struct McImage *im, uint32_t rel, uint32_t count)
{
	if (count == 0 || count > 65536)
		return NULL;
	struct MCFsEntry *e = (struct MCFsEntry *)malloc((size_t)count * sizeof(struct MCFsEntry));
	if (e && img_read_chain(im, rel, count * sizeof(struct MCFsEntry), (uint8_t *)e)) {
		free(e);
		e = NULL;
	}
	return e;
}

/* list the saves in an image (for the save list and the copy) */
int mcio_imgListSaves(const uint8_t *img, uint64_t len, char names[][33], int maxnames)
{
	struct McImage im;
	struct MCFsEntry first;
	if (img_open(&im, img, len) || img_read_chain(&im, im.rootdir, sizeof(first), (uint8_t *)&first))
		return MCIO_COPY_BAD_IMAGE;
	uint32_t count = read_le_uint32((uint8_t *)&first.length);
	struct MCFsEntry *root = img_read_dir(&im, im.rootdir, count);
	if (!root)
		return MCIO_COPY_BAD_IMAGE;
	int n = 0;
	for (uint32_t i = 2; i < count; i++) {
		uint16_t mode = read_le_uint16((uint8_t *)&root[i].mode);
		if ((mode & sceMcFileAttrExists) && (mode & sceMcFileAttrSubdir)) {
			if (n < maxnames) {
				memcpy(names[n], root[i].name, 32);
				names[n][32] = 0;
			}
			n++;
		}
	}
	free(root);
	return n;
}

/* remove a partly copied save */
static void mcio_removeSave(const char *save, struct MCFsEntry *ents, uint32_t count)
{
	char path[80];
	for (uint32_t i = 2; i < count; i++) {
		snprintf(path, sizeof(path), "/%s/%.32s", save, ents[i].name);
		mcio_mcRemove(path);
	}
	snprintf(path, sizeof(path), "/%s", save);
	mcio_mcRmDir(path);
}

/* copy one save folder; returns a MCIO_COPY_* status */
static int mcio_copyOneSave(struct McImage *im, struct MCFsEntry *dirent, int *errcode)
{
	char save[33], path[80];
	memcpy(save, dirent->name, 32);
	save[32] = 0;
	*errcode = 0;

	uint32_t count = read_le_uint32((uint8_t *)&dirent->length);
	struct MCFsEntry *ents = img_read_dir(im, read_le_uint32((uint8_t *)&dirent->cluster), count);
	if (!ents)
		return MCIO_COPY_FAILED_SOURCE;

	/* space it needs: its files, its own folder, and room in the root folder */
	uint32_t need = (count + 1) / 2 + 1;
	for (uint32_t i = 2; i < count; i++) {
		uint16_t mode = read_le_uint16((uint8_t *)&ents[i].mode);
		if (!(mode & sceMcFileAttrExists))
			continue;
		if (mode & sceMcFileAttrSubdir) {	/* PS2 saves never have folders inside */
			free(ents);
			return MCIO_COPY_UNSUPPORTED;
		}
		need += (read_le_uint32((uint8_t *)&ents[i].length) + MCIO_CLUSTERSIZE - 1) / MCIO_CLUSTERSIZE;
	}
	int cardfree = 0;
	if (mcio_mcGetAvailableSpace(&cardfree) != 0 || (uint64_t)need * MCIO_CLUSTERSIZE > (uint64_t)cardfree) {
		free(ents);
		return MCIO_COPY_NO_ROOM;
	}

	snprintf(path, sizeof(path), "/%s", save);
	int r = mcio_mcMkDir(path);
	if (r < 0) {
		free(ents);
		*errcode = r;
		return MCIO_COPY_FAILED;
	}

	uint8_t *data = NULL, *check = NULL;
	for (uint32_t i = 2; i < count && r >= 0; i++) {
		uint16_t mode = read_le_uint16((uint8_t *)&ents[i].mode);
		if (!(mode & sceMcFileAttrExists))
			continue;
		uint32_t flen = read_le_uint32((uint8_t *)&ents[i].length);
		data = (uint8_t *)realloc(data, flen + 1);
		check = (uint8_t *)realloc(check, flen + 1);
		if (!data || !check) {
			r = -1000;
			break;
		}
		if (flen && img_read_chain(im, read_le_uint32((uint8_t *)&ents[i].cluster), flen, data)) {
			free(data);
			free(check);
			mcio_removeSave(save, ents, count);
			free(ents);
			return MCIO_COPY_FAILED_SOURCE;
		}
		snprintf(path, sizeof(path), "/%s/%.32s", save, ents[i].name);

		int fd = mcio_mcOpen(path, sceMcFileCreateFile | sceMcFileAttrWriteable);
		if (fd < 0) {
			r = fd;
			break;
		}
		int w = flen ? mcio_mcWrite(fd, data, (int)flen) : 0;
		int c = mcio_mcClose(fd);
		if (w != (int)flen || c != 0) {
			r = (w < 0) ? w : (c != 0 ? c : -1001);
			break;
		}
		r = Card_SetEntryInfo(path, &ents[i]);
		if (r != 0)
			break;

		/* read it back and compare */
		fd = mcio_mcOpen(path, sceMcFileAttrReadable);
		if (fd < 0) {
			r = fd;
			break;
		}
		int rd = flen ? mcio_mcRead(fd, check, (int)flen) : 0;
		mcio_mcClose(fd);
		if (rd != (int)flen || memcmp(data, check, flen) != 0) {
			r = -1002;	/* what was written didn't read back the same */
			break;
		}
	}
	free(data);
	free(check);

	if (r >= 0) {
		snprintf(path, sizeof(path), "/%s", save);
		r = Card_SetEntryInfo(path, dirent);	/* last, so writing files doesn't change it again */
	}
	if (r < 0) {
		*errcode = r;
		mcio_removeSave(save, ents, count);
		free(ents);
		return MCIO_COPY_FAILED;
	}
	free(ents);
	return MCIO_COPY_DONE;
}

/*
 * mcio_mcCopySavesFromImage: copy every save in a .ps2 image onto the card.
 * The card must already be detected and formatted. Saves already on the card
 * (same folder name) are left alone. results[i] gets each save's outcome.
 * Returns the number of saves in the image, or a negative error.
 */
int mcio_mcCopySavesFromImage(const uint8_t *img, uint64_t len,
	void (*progress)(int done, int total, const char *name),
	struct mcio_copy_result *results, int maxresults)
{
	struct McImage im;
	struct MCFsEntry first;
	int ps, bs, cs, fl;

	if (img_open(&im, img, len) || img_read_chain(&im, im.rootdir, sizeof(first), (uint8_t *)&first))
		return MCIO_COPY_BAD_IMAGE;
	/* Sony's detection stores "not formatted" as -2 and a later check only asks
	 * for non-zero, so check for "formatted" (1) explicitly */
	if (mcio_mcGetInfo(&ps, &bs, &cs, &fl) != 0
		|| (int32_t)read_le_uint32((uint8_t *)&mcio_devinfo.cardform) <= 0)
		return MCIO_COPY_NOT_FORMATTED;

	uint32_t count = read_le_uint32((uint8_t *)&first.length);
	struct MCFsEntry *root = img_read_dir(&im, im.rootdir, count);
	if (!root)
		return MCIO_COPY_BAD_IMAGE;

	/* saves already on the card */
	char (*oncard)[33] = (char (*)[33])calloc(4096, 33);
	int noncard = 0;
	int dfd = mcio_mcDopen((char *)"/");
	if (dfd >= 0) {
		struct io_dirent de;
		while (noncard < 4096 && mcio_mcDread(dfd, &de) > 0) {
			memcpy(oncard[noncard], de.name, 32);
			oncard[noncard][32] = 0;
			noncard++;
		}
		mcio_mcClose(dfd);
	}

	int total = 0;
	for (uint32_t i = 2; i < count; i++) {
		uint16_t mode = read_le_uint16((uint8_t *)&root[i].mode);
		if ((mode & sceMcFileAttrExists) && (mode & sceMcFileAttrSubdir))
			total++;
	}

	int n = 0;
	for (uint32_t i = 2; i < count; i++) {
		uint16_t mode = read_le_uint16((uint8_t *)&root[i].mode);
		if (!(mode & sceMcFileAttrExists) || !(mode & sceMcFileAttrSubdir))
			continue;
		char name[33];
		memcpy(name, root[i].name, 32);
		name[32] = 0;
		if (progress)
			progress(n, total, name);

		int status, err = 0, exists = 0;
		for (int k = 0; k < noncard && !exists; k++)
			exists = (strcmp(oncard[k], name) == 0);
		if (exists)
			status = MCIO_COPY_ALREADY_THERE;
		else
			status = mcio_copyOneSave(&im, &root[i], &err);

		if (n < maxresults) {
			memcpy(results[n].name, name, 33);
			results[n].status = status;
			results[n].error = err;
		}
		n++;
	}
	if (progress)
		progress(total, total, "");
	free(oncard);
	free(root);
	return n;
}

/* what went wrong in the last failed block write, for the error message */
static char mcio_copy_problem[640] = "";
static char mcio_copy_note[256] = "";	/* a recovery that was needed, even if the copy then worked */

int mcio_mcLastCopyNote(char *out, int outsize)
{
	snprintf(out, outsize, "%s", mcio_copy_note);
	return mcio_copy_note[0] != 0;
}

/* write a block's pages (skipping blank ones) to the real card */
static int stg_write_pages(int blk, uint8_t *content)
{
	McStage *st = mcio_stage;
	uint8_t erase_byte = (st->flags & CF_ERASE_ZEROES) ? 0x00 : 0xFF;
	for (int p = 0; p < st->ppb; p++) {
		uint8_t *pg = content + (size_t)p * st->stride;
		int blank = 1;
		for (int i = 0; i < st->stride && blank; i++)
			blank = (pg[i] == erase_byte);
		if (!blank) {
			int r = Card_WritePageData(blk * st->ppb + p, pg, pg + st->pagesize);
			if (r != sceMcResSucceed) {
				snprintf(mcio_copy_problem, sizeof(mcio_copy_problem), "block %d page %d: writing it failed (code %d)", blk, p, r);
				return -1;
			}
		}
	}
	return 0;
}

int mcio_mcLastCopyProblem(char *out, int outsize)
{
	snprintf(out, outsize, "%s", mcio_copy_problem);
	return mcio_copy_problem[0] != 0;
}

/* read a block back from the real card and compare it: the data, and the
 * ECC bytes of the spare area (3 per 128 bytes; Sony's driver ignores the rest) */
static int stg_verify_pages(int blk, uint8_t *content, uint8_t *rpage, uint8_t *rspare)
{
	McStage *st = mcio_stage;
	int eccbytes = (st->pagesize >> 7) * 3;
	for (int p = 0; p < st->ppb; p++) {
		uint8_t *pg = content + (size_t)p * st->stride;
		/* read back with Sony's own page read: the same path a full format uses */
		memset(rspare, 0, 32);
		int rr = Card_ReadPageData(blk * st->ppb + p, rpage, rspare);
		if (rr != sceMcResSucceed) {
			snprintf(mcio_copy_problem, sizeof(mcio_copy_problem), "block %d page %d: reading it back failed (code %d)", blk, p, rr);
			return -1;
		}
		int ndiff = 0, first = -1;
		for (int i = 0; i < st->pagesize; i++)
			if (rpage[i] != pg[i]) {
				if (first < 0)
					first = i;
				ndiff++;
			}
		if (ndiff) {
			/* a second opinion from the other page reader, to tell a bad write from a bad read */
			static uint8_t page2[1024], spare2[32];
			int r2 = stg_real_read_page(blk * st->ppb + p, page2, spare2);
			int same2 = (r2 == 0) && memcmp(page2, pg, st->pagesize) == 0;
			snprintf(mcio_copy_problem, sizeof(mcio_copy_problem),
				"block %d page %d: %d data byte(s) read back wrong, first at byte %d (wrote %02X, read %02X); second read %s",
				blk, p, ndiff, first, pg[first], rpage[first], r2 ? "failed" : (same2 ? "matched" : "also wrong"));
			return -1;
		}
		if (st->flags & CF_USE_ECC) {
			for (int i = 0; i < eccbytes; i++)
				if (rspare[i] != pg[st->pagesize + i]) {
					snprintf(mcio_copy_problem, sizeof(mcio_copy_problem),
						"block %d page %d: ECC byte %d read back wrong (wrote %02X, read %02X)",
						blk, p, i, pg[st->pagesize + i], rspare[i]);
					return -1;
				}
		}
	}
	return 0;
}

/* the card's security handshake, as done before formatting */
static void stg_handshake(void)
{
	CardAuth_Reset();
	Card_Authentificate();
	Card_Validate();
	Card_SetTerminationCode();
}

/* send the erase commands by hand and record what the card answers, for the error message */
static void stg_probe_erase(int blk, char *out, int outsize)
{
	McStage *st = mcio_stage;
	struct usbio_data *io = (struct usbio_data *)stg_io;
	int len = 0;

	memset(io->mc_data, 0, 9);
	io->mc_data[0] = 0x81;
	io->mc_data[1] = 0x21;
	append_le_uint32(&io->mc_data[2], (uint32_t)(blk * st->ppb));
	io->mc_data[6] = stg_edc(&io->mc_data[2], 4);
	io->mc_data_len = 9;
	append_le_uint16((uint8_t *)&io->dev_data, 0x42aa);
	int w = usbd_bulk_write(stg_io, io->mc_data_len + USBIO_DATA_HDRLEN);
	int rd = usbd_bulk_read(stg_io, sizeof(stg_io));
	len += snprintf(out + len, outsize - len, "card replies: 21 -> sent %d got %d [%04X %02X %02X %02X %02X %02X %02X %02X %02X %02X]",
		w, rd, read_le_uint16((uint8_t *)&io->dev_data), io->mc_data[0], io->mc_data[1], io->mc_data[2], io->mc_data[3],
		io->mc_data[4], io->mc_data[5], io->mc_data[6], io->mc_data[7], io->mc_data[8]);

	memset(io->mc_data, 0, 4);
	io->mc_data[0] = 0x81;
	io->mc_data[1] = 0x82;
	io->mc_data_len = 4;
	append_le_uint16((uint8_t *)&io->dev_data, 0x42aa);
	w = usbd_bulk_write(stg_io, io->mc_data_len + USBIO_DATA_HDRLEN);
	rd = usbd_bulk_read(stg_io, sizeof(stg_io));
	len += snprintf(out + len, outsize - len, "; 82 -> got %d [%04X %02X %02X %02X %02X]",
		rd, read_le_uint16((uint8_t *)&io->dev_data), io->mc_data[0], io->mc_data[1], io->mc_data[2], io->mc_data[3]);

	int polls = 0, first = -1;
	do {	/* wait for the erase to finish, like Sony's routine (up to 100 status checks) */
		memset(io->mc_data, 0, 4);
		io->mc_data[0] = 0x81;
		io->mc_data[1] = 0x12;
		io->mc_data_len = 4;
		append_le_uint16((uint8_t *)&io->dev_data, 0x42aa);
		w = usbd_bulk_write(stg_io, io->mc_data_len + USBIO_DATA_HDRLEN);
		rd = usbd_bulk_read(stg_io, sizeof(stg_io));
		if (first < 0)
			first = io->mc_data[3];
		polls++;
	} while (polls < 100 && !(read_le_uint16((uint8_t *)&io->dev_data) == 0x5a55 && io->mc_data[3] == 0x5a));
	snprintf(out + len, outsize - len, "; 12 -> first %02X, after %d check(s) [%04X %02X %02X %02X %02X]",
		first, polls, read_le_uint16((uint8_t *)&io->dev_data), io->mc_data[0], io->mc_data[1], io->mc_data[2], io->mc_data[3]);
}

/* re-detect the card the way 'to Card' does before writing */
static void stg_redetect(void)
{
	int a, b, c, d;
	mcio_init();
	mcio_mcGetRawInfo(&a, &b, &c, &d);
}

/* a fresh handshake, then ask for the card's specs */
static void stg_handshake_specs(void)
{
	uint16_t ps, bs;
	int32_t cs;
	uint8_t fl;
	stg_handshake();
	Card_GetSpecs(&ps, &bs, &cs, &fl);
}

static int stg_erase(int blk)
{
	int r = Card_EraseBlock(blk, NULL, NULL), r1 = r, r2 = 0, r3 = 0;
	if (r != sceMcResSucceed) {	/* 1. plain retry */
		r = Card_EraseBlock(blk, NULL, NULL);
		if (r == sceMcResSucceed && !mcio_copy_note[0])
			snprintf(mcio_copy_note, sizeof(mcio_copy_note), "erasing block %d needed a second try (first: %d)", blk, r1);
	}
	if (r != sceMcResSucceed) {	/* 2. fresh handshake + specs */
		stg_handshake_specs();
		r = r2 = Card_EraseBlock(blk, NULL, NULL);
		if (r == sceMcResSucceed && !mcio_copy_note[0])
			snprintf(mcio_copy_note, sizeof(mcio_copy_note), "erasing block %d needed a fresh handshake (first: %d)", blk, r1);
	}
	if (r != sceMcResSucceed) {	/* 3. full re-detection, as 'to Card' does */
		stg_redetect();
		r = r3 = Card_EraseBlock(blk, NULL, NULL);
		if (r == sceMcResSucceed && !mcio_copy_note[0])
			snprintf(mcio_copy_note, sizeof(mcio_copy_note), "erasing block %d needed the card re-detected (first: %d, after handshake: %d)", blk, r1, r2);
	}
	if (r != sceMcResSucceed) {
		char replies[200];
		stg_probe_erase(blk, replies, sizeof(replies));
		snprintf(mcio_copy_problem, sizeof(mcio_copy_problem), "block %d: erasing it failed (codes %d, %d, %d after handshake, %d after re-detect); %s", blk, r1, r, r2, r3, replies);
	}
	return r == sceMcResSucceed;
}

/* --- reading the staged card's file system, to order the final writes --- */
static int stg_cluster(int cluster, uint8_t *out)
{
	McStage *st = mcio_stage;
	int ppc = MCIO_CLUSTERSIZE / st->pagesize;
	for (int k = 0; k < ppc; k++) {
		int page = cluster * ppc + k, blk = page / st->ppb;
		if (blk < 0 || blk >= st->blocks || !st->loaded[blk])
			return -1;
		memcpy(out + k * st->pagesize, &st->cur[blk][(size_t)(page % st->ppb) * st->stride], st->pagesize);
	}
	return 0;
}

/* a cluster as it was on the card before the copy (only blocks read from the card) */
static int stg_cluster_orig(int cluster, uint8_t *out)
{
	McStage *st = mcio_stage;
	int ppc = MCIO_CLUSTERSIZE / st->pagesize;
	for (int k = 0; k < ppc; k++) {
		int page = cluster * ppc + k, blk = page / st->ppb;
		if (blk < 0 || blk >= st->blocks || !st->known[blk])
			return -1;
		memcpy(out + k * st->pagesize, &st->orig[blk][(size_t)(page % st->ppb) * st->stride], st->pagesize);
	}
	return 0;
}

/*
 * Blocks whose every cluster is free in the card's file table hold nothing
 * that matters: instead of reading them from the card (16 page reads each),
 * treat them as blank. Sony's code only ever erases such a block before
 * writing it, so whatever leftovers are really there make no difference.
 * Saves reading most of the card when copying onto an empty one.
 */
static void stg_presume_free_blocks(void)
{
	McStage *st = mcio_stage;
	int ppc = MCIO_CLUSTERSIZE / st->pagesize;
	int cpb = st->ppb / ppc;
	uint8_t erase_byte = (st->flags & CF_ERASE_ZEROES) ? 0x00 : 0xFF;
	static uint8_t sb[MCIO_CLUSTERSIZE], ic[MCIO_CLUSTERSIZE], fc[MCIO_CLUSTERSIZE];
	if (cpb <= 0)
		return;

	stg_load(0);
	if (st->error || stg_cluster_orig(0, sb) != 0 || memcmp(sb, SUPERBLOCK_MAGIC, 28) != 0)
		return;
	uint32_t alloc_offset = read_le_uint32(sb + 0x34);
	uint32_t alloc_end = read_le_uint32(sb + 0x38);
	uint32_t clusters = read_le_uint32(sb + 0x30);
	if (read_le_uint16(sb + 0x28) != st->pagesize || read_le_uint16(sb + 0x2a) != ppc
		|| read_le_uint16(sb + 0x2c) != st->ppb || clusters != (uint32_t)st->blocks * cpb
		|| alloc_offset >= clusters || alloc_end > clusters - alloc_offset)
		return;	/* doesn't describe this card: read everything */

	std::vector<uint8_t> used(st->blocks, 0);
	for (uint32_t c = 0; c < alloc_offset; c++)
		used[c / cpb] = 1;	/* header, file table */
	for (uint32_t c = alloc_offset + alloc_end; c < clusters; c++)
		used[c / cpb] = 1;	/* backup blocks, anything past the save area */
	uint32_t per = MCIO_CLUSTERSIZE / 4;
	for (uint32_t rel = 0; rel < alloc_end; rel += per) {
		uint32_t fat_index = rel / per;
		if (fat_index / per >= 32)
			return;
		uint32_t ifc = read_le_uint32(sb + 0x50 + (fat_index / per) * 4);
		if (ifc >= clusters)
			return;
		stg_load((int)(ifc * ppc / st->ppb));
		if (st->error || stg_cluster_orig((int)ifc, ic) != 0)
			return;
		uint32_t fatc = read_le_uint32(ic + (fat_index % per) * 4);
		if (fatc >= clusters)
			return;
		stg_load((int)(fatc * ppc / st->ppb));
		if (st->error || stg_cluster_orig((int)fatc, fc) != 0)
			return;
		for (uint32_t j = 0; j < per && rel + j < alloc_end; j++) {
			uint32_t e = read_le_uint32(fc + j * 4);
			if ((e & 0x80000000) && e != 0xfffffffd)	/* in use (Sony: free = top bit clear) */
				used[(rel + j + alloc_offset) / cpb] = 1;
		}
	}
	used[(alloc_offset + read_le_uint32(sb + 0x3c)) / cpb] = 1;	/* the root folder, always */
	for (int b = 0; b < st->blocks; b++) {
		if (used[b] || st->loaded[b])
			continue;
		st->cur[b].assign((size_t)st->ppb * st->stride, erase_byte);
		st->orig[b] = st->cur[b];
		st->loaded[b] = 1;
		st->known[b] = 1;
	}
}

/*
 * Which blocks held data the card's file system was using before the copy:
 * the header and file table area, and every block with a cluster in use in the
 * old file table. Other blocks may still hold old leftovers (a quick format
 * doesn't erase them, just like on a PS2), but nothing points to them, so they
 * can be written directly. If the old file table can't be read, every block
 * that wasn't blank is treated as in use (the safe choice).
 */
static std::vector<uint8_t> stg_blocks_in_use(void)
{
	McStage *st = mcio_stage;
	int ppc = MCIO_CLUSTERSIZE / st->pagesize;
	int cpb = st->ppb / ppc;
	uint8_t erase_byte = (st->flags & CF_ERASE_ZEROES) ? 0x00 : 0xFF;
	std::vector<uint8_t> used(st->blocks, 0), fallback(st->blocks, 0);
	static uint8_t sb[MCIO_CLUSTERSIZE], ic[MCIO_CLUSTERSIZE], fc[MCIO_CLUSTERSIZE];

	for (int b = 0; b < st->blocks; b++)
		if (st->known[b])
			for (size_t i = 0; i < st->orig[b].size() && !fallback[b]; i++)
				fallback[b] = (st->orig[b][i] != erase_byte);

	if (stg_cluster_orig(0, sb) != 0 || memcmp(sb, SUPERBLOCK_MAGIC, 28) != 0)
		return fallback;
	uint32_t alloc_offset = read_le_uint32(sb + 0x34);
	uint32_t alloc_end = read_le_uint32(sb + 0x38);
	uint32_t clusters = read_le_uint32(sb + 0x30);
	if (alloc_offset >= clusters || alloc_end > clusters)
		return fallback;
	for (uint32_t c = 0; c < alloc_offset; c++)
		used[c / cpb] = 1;	/* header, file table */

	uint32_t per = MCIO_CLUSTERSIZE / 4;
	for (uint32_t rel = 0; rel < alloc_end; rel += per) {
		uint32_t fat_index = rel / per;
		uint32_t ifc = read_le_uint32(sb + 0x50 + (fat_index / per) * 4);
		if (ifc >= clusters || stg_cluster_orig((int)ifc, ic) != 0)
			return fallback;
		uint32_t fatc = read_le_uint32(ic + (fat_index % per) * 4);
		if (fatc >= clusters || stg_cluster_orig((int)fatc, fc) != 0)
			return fallback;
		for (uint32_t j = 0; j < per && rel + j < alloc_end; j++) {
			uint32_t e = read_le_uint32(fc + j * 4);
			if ((e & 0x80000000) && e != 0xfffffffd)	/* in use (0xfffffffd = damaged, never used) */
				used[(rel + j + alloc_offset) / cpb] = 1;
		}
	}
	return used;
}

/*
 * Order the blocks to write so that stopping part-way (a pulled cable, a
 * failing block) leaves the card consistent: brand-new data first (nothing
 * points to it yet), then other changed blocks, then the file table, and the
 * root folder last, since that is what makes the new saves appear.
 */
static void stg_order_for_safety(std::vector<int> &todo, int b2, const std::vector<uint8_t> &inuse)
{
	McStage *st = mcio_stage;
	int ppc = MCIO_CLUSTERSIZE / st->pagesize;
	int cpb = st->ppb / ppc;
	std::vector<int> rank(st->blocks, 1);
	static uint8_t sb[MCIO_CLUSTERSIZE], c1[MCIO_CLUSTERSIZE], c2[MCIO_CLUSTERSIZE];


	if (stg_cluster(0, sb) == 0 && memcmp(sb, SUPERBLOCK_MAGIC, 28) == 0) {
		uint32_t alloc_offset = read_le_uint32(sb + 0x34);
		uint32_t root = read_le_uint32(sb + 0x3c);
		uint32_t clusters = read_le_uint32(sb + 0x30);
		/* the file table: indirect clusters and the FAT clusters they list */
		for (int i = 0; i < 32; i++) {
			uint32_t ifc = read_le_uint32(sb + 0x50 + i * 4);
			if (ifc == 0 || ifc >= clusters)
				break;
			rank[ifc / cpb] = 2;
			if (stg_cluster((int)ifc, c1) == 0) {
				for (int j = 0; j < MCIO_CLUSTERSIZE / 4; j++) {
					uint32_t fc = read_le_uint32(c1 + j * 4);
					if (fc > 0 && fc < clusters)
						rank[fc / cpb] = 2;
				}
			}
		}
		/* the root folder: follow its chain in the file table. Its first block
		 * (which holds the number of entries) goes very last. */
		uint32_t rel = root, steps = 0;
		int first_root_block = -1;
		while (steps++ < 4096) {
			uint32_t abs = rel + alloc_offset;
			if (abs >= clusters)
				break;
			if (rank[abs / cpb] < 3)
				rank[abs / cpb] = 3;
			if (steps == 1)
				first_root_block = (int)(abs / cpb);
			uint32_t fat_index = rel / 256, entry;
			uint32_t ifc = read_le_uint32(sb + 0x50 + (fat_index / 256) * 4);
			if (stg_cluster((int)ifc, c1) != 0 || stg_cluster((int)read_le_uint32(c1 + (fat_index % 256) * 4), c2) != 0)
				break;
			entry = read_le_uint32(c2 + (rel % 256) * 4);
			if ((entry & 0x80000000) == 0 || entry == 0xffffffff)
				break;
			rel = entry & 0x7fffffff;
		}
		if (first_root_block >= 0)
			rank[first_root_block] = 5;	/* holds the entry count: the very last block of the copy */
	}
	if (rank[0] < 4)
		rank[0] = 4;	/* the superblock's block, if it changed, near the end too */
	if (b2 >= 0 && b2 < st->blocks)
		rank[b2] = 6;	/* clearing the backup marker block: the very end */

	/* a block that was empty before holds only new data that nothing on the old card
	 * points to, so it always goes first, whatever it holds (new saves, new folder space) */
	for (size_t k = 0; k < todo.size(); k++)
		if (!inuse[todo[k]])
			rank[todo[k]] = 0;	/* wasn't in use before: holds only new data nothing points to yet */

	std::stable_sort(todo.begin(), todo.end(), [&rank](int a, int b) { return rank[a] < rank[b]; });
}

static void (*mcio_copy_progress)(int stage, int done, int total, const char *name) = NULL;
static void mcio_copy_progress_stage1(int done, int total, const char *name)
{
	if (mcio_copy_progress)
		mcio_copy_progress(1, done, total, name);
}

/*
 * mcio_mcCopySavesToCard: copy the saves of a .ps2 image onto the card in the
 * adapter. The copy runs against a copy of the card in memory (Sony's file
 * system code, so damaged blocks and the PS2's space limits are respected);
 * then each changed block is written to the real card once and read back.
 * If anything fails before that last step, the card is left untouched.
 *   progress(stage, done, total, name): stage 1 = copying saves,
 *                                       stage 2 = writing blocks to the card.
 * Returns the number of saves in the image, or a negative error.
 * *writeError is set to the block number if writing to the card failed.
 */
int mcio_mcCopySavesToCard(const uint8_t *img, uint64_t len,
	void (*progress)(int stage, int done, int total, const char *name),
	struct mcio_copy_result *results, int maxresults, int *failedBlock)
{
	int ps, bs, cs, fl, r, n;
	*failedBlock = -1;

	/* the real card: handshake and its geometry */
	if (mcio_mcGetRawInfo(&ps, &bs, &cs, &fl) != 0 || ps <= 0 || ps > 1024 || bs <= 0 || bs > 32)
		return sceMcResFailDetect;

	McStage *st = new McStage();
	st->pagesize = ps;
	st->ppb = bs;
	st->pages = cs / ps;
	st->flags = fl;
	st->spare = ps >> 5;
	st->stride = ps + st->spare;
	st->blocks = st->pages / bs;
	st->cur.resize(st->blocks);
	st->orig.resize(st->blocks);
	st->loaded.assign(st->blocks, 0);
	st->known.assign(st->blocks, 0);
	st->dirty.assign(st->blocks, 0);
	st->error = 0;
	mcio_stage = st;
	mcio_copy_problem[0] = 0;
	mcio_copy_note[0] = 0;

	/* blocks the card's file table says are empty needn't be read */
	stg_presume_free_blocks();

	/* 1. do the whole copy against memory */
	mcio_stage_active = 1;
	memset((void *)&mcio_devinfo, 0, sizeof(mcio_devinfo));
	Card_InvFileHandles();
	mcio_init();
	mcio_copy_progress = progress;
	n = mcio_mcCopySavesFromImage(img, len, progress ? mcio_copy_progress_stage1 : NULL, results, maxresults);
	mcio_stage_active = 0;

	/* the shared request buffer goes back to the real adapter: make sure its
	 * header padding byte is 0 again, whatever happened in memory */
	iodata->pad = 0;

	r = n;
	if (n >= 0 && st->error)
		r = MCIO_COPY_READ_ERROR;	/* part of the card couldn't be read reliably */

	/* 2. write each changed block to the real card once, and read it back.
	 * Start with a fresh handshake, as a format does before it erases. */
	if (r >= 0) {
		stg_redetect();
		uint8_t erase_byte = (fl & CF_ERASE_ZEROES) ? 0x00 : 0xFF;
		std::vector<int> todo;
		for (int b = 0; b < st->blocks; b++)
			if (st->dirty[b] && !(st->known[b] && st->cur[b] == st->orig[b]))
				todo.push_back(b);
		/* the card's backup blocks (Sony's driver used them as scratch space in memory) */
		int b1 = -1, b2 = -1;
		{
			static uint8_t sbc[MCIO_CLUSTERSIZE];
			if (stg_cluster(0, sbc) == 0 && memcmp(sbc, SUPERBLOCK_MAGIC, 28) == 0) {
				b1 = (int)read_le_uint32(sbc + 0x40);
				b2 = (int)read_le_uint32(sbc + 0x44);
			}
			if (b1 < 0 || b1 >= st->blocks || b2 < 0 || b2 >= st->blocks || b1 == b2)
				b1 = b2 = -1;
		}
		/* backup block 1 only holds scratch data: never write it from memory */
		for (size_t k = 0; k < todo.size(); k++)
			if (todo[k] == b1) {
				todo.erase(todo.begin() + k);
				break;
			}
		std::vector<uint8_t> inuse = stg_blocks_in_use();
		stg_order_for_safety(todo, b2, inuse);
		static uint8_t rpage[1024], rspare[32];
		for (size_t k = 0; k < todo.size() && r >= 0; k++) {
			int b = todo[k], good = 0;
			if (progress)
				progress(2, (int)k, (int)todo.size(), "");
			/* a block that held data before is replaced the way Sony's driver does it:
			 * new contents first go to backup block 1 with a marker in backup block 2,
			 * so if writing stops part-way the PS2 (or AnthonyPS2) finishes the job
			 * from the backup the next time it reads the card */
			int held_data = inuse[b] && b != b2;	/* the old file system was using this block */
			int backup_ok = !(held_data && b1 >= 0);
			for (int attempt = 0; attempt < 2 && !backup_ok; attempt++) {
				static uint8_t marker[1024], mspare[32];
				memset(marker, erase_byte, ps);
				append_le_uint32(marker, (uint32_t)b | 0x80000000);
				mcio_mcCalcPageEcc(marker, mspare, ps);
				backup_ok = stg_erase(b2) && stg_erase(b1)
					&& (Card_WritePageData(b2 * bs, marker, mspare) == sceMcResSucceed)
					&& (stg_write_pages(b1, &st->cur[b][0]) == 0)
					&& (stg_verify_pages(b1, &st->cur[b][0], rpage, rspare) == 0)
					&& (Card_WritePageData(b2 * bs + 1, marker, mspare) == sceMcResSucceed);
			}
			/* only touch the real block once its backup is safely in place; if writing
			 * it fails, the marker stays so the next mount restores it from the backup */
			for (int attempt = 0; attempt < 2 && backup_ok && !good; attempt++)
				good = stg_erase(b)
					&& (stg_write_pages(b, &st->cur[b][0]) == 0)
					&& (stg_verify_pages(b, &st->cur[b][0], rpage, rspare) == 0);
			if (good && held_data && b1 >= 0)
				good = stg_erase(b2);	/* done: clear the marker */
			if (!good) {
				char detail[640];
				snprintf(detail, sizeof(detail), "%s (writing %s block %d, the %d%s of %d blocks to write)",
					mcio_copy_problem, (held_data && b1 >= 0) ? "protected" : "new-data", b,
					(int)k + 1, (k == 0) ? "st" : (k == 1) ? "nd" : (k == 2) ? "rd" : "th", (int)todo.size());
				snprintf(mcio_copy_problem, sizeof(mcio_copy_problem), "%s", detail);
				*failedBlock = b;
				r = MCIO_COPY_WRITE_ERROR;
			}
		}
		if (progress)
			progress(2, (int)todo.size(), (int)todo.size(), "");
	}

	mcio_stage = NULL;
	delete st;
	memset((void *)&mcio_devinfo, 0, sizeof(mcio_devinfo));
	Card_InvFileHandles();
	Card_ClearCache();
	return r;
}

int mcio_mcGetAvailableSpace(int *cardfree)
{
	register int r;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	if (read_le_uint32((uint8_t *)&mcdi->cardform) == sceMcResNoFormat)
		return sceMcResNoFormat;

	r = Card_FindFree(0);
	if (r == sceMcResFullDevice) {
		*cardfree = 0;	/* was overwritten with a negative number */
		return 0;
	}
	else if (r < 0)
		return r;

	*cardfree = r * MCIO_CLUSTERSIZE;

	return 0;
}

int mcio_mcReadPage(int pagenum, void *buf)
{
	return Card_ReadPage((int32_t)pagenum, (uint8_t *)buf);
}

//ReadPage with ECCbuf
/*
 * mcio_mcReadPageRaw: read a page and its spare area exactly as stored on the
 * card, WITHOUT applying ECC correction. Used to verify writes: the image's ECC
 * bytes may not match its data (harmless on a PS2 when the superblock does not
 * enable ECC), and applying correction would then alter correctly-written data.
 */
int mcio_mcReadPageRaw(int pagenum, void *pagedata, void *sparebuf)
{
	for (int retries = 0; retries < 3; retries++) {
		if (Card_ReadPageData((int32_t)pagenum, (uint8_t *)pagedata, (uint8_t *)sparebuf) == sceMcResSucceed)
			return 0;
	}
	return -1;
}
int mcio_mcReadPageWithEcc(int pagenum, void *pagedata, void *eccbuf)
{
	return Card_ReadPageWithEcc((int32_t)pagenum, (uint8_t *)pagedata, (uint8_t *)eccbuf);
}
int mcio_mcUnformat(void)
{
	int r;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	r = Card_Unformat();
	if (r != sceMcResSucceed)
		return r;

	return 0;
}

/* pagedata, eccbufはページごとの配列*/
int mcio_mcWriteBlock(int block, uint8_t **pagedata, uint8_t **eccbuf)
{
	int r = 0;
	struct MCDevInfo *mcdi = (struct MCDevInfo *)&mcio_devinfo;
	uint16_t blocksize = read_le_uint16((uint8_t *)&mcdi->blocksize);
	/* 書き込む前に、ブロック単位で消去を行う必要がある。*/
	r = Card_EraseBlock(block, NULL, NULL);
	if (r != sceMcResSucceed)
		return r;

	for (int i = 0; i < blocksize; i++)
	{
		r = Card_WritePageData(block*blocksize + i, pagedata[i], eccbuf[i]);
		if (r != sceMcResSucceed)
			return r;
	}
	return sceMcResSucceed;
}

int mcio_mcFormat(void)
{
	int r;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	r = Card_Format();
	if (r != sceMcResSucceed)
		return r;

	return 0;
}

int mcio_mcRemove(char *filename)
{
	int r;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	r = Card_Delete(filename, 0);
	if (r < -9) {
		Card_InvFileHandles();
		Card_ClearCache();
	}

	return r;
}

int mcio_mcRmDir(char *dirname)
{
	int r;

	r = mcio_mcDetect();
	if (r != sceMcResSucceed)
		return r;

	r = Card_Delete(dirname, 0);
	if (r < -9) {
		Card_InvFileHandles();
		Card_ClearCache();
	}

	return r;
}

int mcio_mcGetKelfContentKeyOffset(uint8_t *KelfHeader)
{
	return meGetContentKeyOffset(KelfHeader);
}

int mcio_mcEncryptContentKey(uint8_t *KelfHeader, uint8_t *ContentKey)
{
	int i, r;

	/* Card Auth is needed to fill crypto context */
	r = Card_Authentificate();
	if (r != sceMcResSucceed)
		return r;

	/* Decrypts ContentKey from disk signed Kelf Header */
	meDecryptDiskContentKey(KelfHeader);

	/* Encrypts the ContentKey with the SessionKey */
	meEncryptCardContentKey(ContentKey);

	/* Now send the encrypted ContentKey to internal's MC processor.
	 * It will decrypt it with the SessionKey, and reencrypt it with
	 * it's StorageKey
	 */
	for (i = 0; i < 4; i++) {
		CardAuth_Cmd(0xf2, 0x50);
		CardAuth_Cmd_Write(0xf2, 0x51, &ContentKey[i * 8]);
		CardAuth_Cmd(0xf2, 0x52);
		CardAuth_Cmd_Read(0xf2, 0x53, &ContentKey[i * 8]);
	}

	/* Here in ContentKey we get the valid ContentKey for kelf/mc, that is
	 * E(Kstm, CK)
	 */

	return 0;
}

