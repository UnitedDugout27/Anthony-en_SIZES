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

#ifndef __MCIO_H__
#define __MCIO_H__

#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>

#pragma pack (1)
struct sceMcStDateTime {
	uint8_t  Resv2;
	uint8_t  Sec;
	uint8_t  Min;
	uint8_t  Hour;
	uint8_t  Day;
	uint8_t  Month;
	uint16_t Year;
}/* __attribute__((packed))*/;

struct io_stat {
	uint32_t mode;
	uint32_t attr;
	uint32_t size;
	struct sceMcStDateTime ctime;
	struct sceMcStDateTime mtime;
}/* __attribute__((packed))*/;

struct io_dirent {
	struct io_stat stat;
	char name[256];
	uint32_t unknown;
}/* __attribute__((packed))*/;
#pragma pack ()

int mcio_init(void);
int mcio_mcDetect(void);
int mcio_mcGetInfo(int *pagesize, int *blocksize, int *cardsize, int *cardflags);
int mcio_mcGetRawInfo(int *pagesize, int *blocksize, int *cardsize, int *cardflags);
int mcio_mcDiagnose(char *out, int outsize);
int mcio_mcPing(char *out, int outsize);
void mcio_mcCalcPageEcc(uint8_t *pagebuf, uint8_t *sparebuf, int pagesize);
int mcio_mcReadPageRaw(int pagenum, void *pagedata, void *sparebuf);
int mcio_mcGetAvailableSpace(int *cardfree);
int mcio_mcOpen(char *filename, int flag);
int mcio_mcClose(int fd);
int mcio_mcRead(int fd, void *buf, int length);
int mcio_mcWrite(int fd, void *buf, int length);
int mcio_mcSeek(int fd, int offset, int origin);
int mcio_mcCreateCrossLinkedFile(char *real_filename, char *dummy_filename);
int mcio_mcDopen(char *dirname);
int mcio_mcDclose(int fd);
int mcio_mcDread(int fd, struct io_dirent *dirent);
int mcio_mcMkDir(char *dirname);
int mcio_mcReadPage(int pagenum, void *buf);
int mcio_mcReadPageWithEcc(int pagenum, void *buf, void *eccbuf);
int mcio_mcWriteBlock(int block, uint8_t **pagedata, uint8_t **eccbuf);
int mcio_mcUnformat(void);
int mcio_mcFormat(void);
int mcio_mcFormatCard(int fullTest, void (*progress)(int stage, int done, int total), int *badBlocks, int *badCount);
#define MCIO_FMT_TOO_MANY_BAD	(-200)	/* more damaged blocks than a card may have (about 2%) */
#define MCIO_FMT_BLOCK0_BAD	(-201)	/* block 0 (the superblock) is damaged */
#define MCIO_FMT_BAD_GEOMETRY	(-202)	/* the card reported an unusable size/layout */
#define MCIO_FMT_FAKE_SIZE	(-203)	/* the card is smaller than it claims and wraps around */
void mcio_mcFormatInfo(int *blocks, int *badLimit, int *realBlocks);

/* copying saves from a .ps2 image onto a card, one save at a time */
#define MCIO_COPY_DONE            0	/* copied and checked */
#define MCIO_COPY_ALREADY_THERE   1	/* a save with that folder name is already on the card; left alone */
#define MCIO_COPY_NO_ROOM         2	/* not enough free space for it */
#define MCIO_COPY_FAILED          3	/* writing it failed; any partial copy was removed */
#define MCIO_COPY_FAILED_SOURCE   4	/* the save is damaged in the image file */
#define MCIO_COPY_UNSUPPORTED     5	/* has folders inside it (not a normal PS2 save) */
#define MCIO_COPY_BAD_IMAGE       (-210)	/* the loaded data isn't a readable .ps2 card image */
#define MCIO_COPY_NOT_FORMATTED   (-211)	/* the card isn't formatted */
#define MCIO_COPY_READ_ERROR      (-212)	/* part of the card could not be read reliably; nothing was written */
#define MCIO_COPY_WRITE_ERROR     (-213)	/* a block could not be written to the card (see failedBlock) */
struct mcio_copy_result {
	char name[33];
	int status;
	int error;
};
int mcio_imgListSaves(const uint8_t *img, uint64_t len, char names[][33], int maxnames);
int mcio_mcCopySavesFromImage(const uint8_t *img, uint64_t len,
	void (*progress)(int done, int total, const char *name),
	struct mcio_copy_result *results, int maxresults);
int mcio_mcCopySavesToCard(const uint8_t *img, uint64_t len,
	void (*progress)(int stage, int done, int total, const char *name),
	struct mcio_copy_result *results, int maxresults, int *failedBlock);
int mcio_mcLastCopyProblem(char *out, int outsize);
int mcio_mcLastCopyNote(char *out, int outsize);
int mcio_mcRemove(char *filename);
int mcio_mcRmDir(char *dirname);
int mcio_mcGetKelfContentKeyOffset(uint8_t *KelfHeader);
int mcio_mcEncryptContentKey(uint8_t *KelfHeader, uint8_t *ContentKey);

/* MC error codes */
#define sceMcResSucceed			 0
#define sceMcResChangedCard		-1
#define sceMcResNoFormat		-2
#define sceMcResFullDevice		-3
#define sceMcResNoEntry			-4
#define sceMcResDeniedPermit		-5
#define sceMcResNotEmpty		-6
#define sceMcResUpLimitHandle		-7
#define sceMcResFailReplace		-8
#define sceMcResFailResetAuth		-11
#define sceMcResFailDetect		-12
#define sceMcResFailDetect2		-13
#define sceMcResFailReadCluster		-21
#define sceMcResFailCheckBackupBlocks	-47
#define sceMcResFailIO			-48
#define sceMcResFailSetDeviceSpecs	-49
#define sceMcResDeniedPS1Permit		-51
#define sceMcResFailAuth		-90
#define sceMcResNotDir			-100
#define sceMcResNotFile			-101

/* file attributes */
#define sceMcFileAttrReadable         0x0001
#define sceMcFileAttrWriteable        0x0002
#define sceMcFileAttrExecutable       0x0004
#define sceMcFileAttrDupProhibit      0x0008
#define sceMcFileAttrFile             0x0010
#define sceMcFileAttrSubdir           0x0020
#define sceMcFileCreateDir            0x0040
#define sceMcFileAttrClosed           0x0080
#define sceMcFileCreateFile           0x0200
#define sceMcFile0400		      0x0400
#define sceMcFileAttrPDAExec          0x0800
#define sceMcFileAttrPS1              0x1000
#define sceMcFileAttrHidden           0x2000
#define sceMcFileAttrExists           0x8000

#endif

