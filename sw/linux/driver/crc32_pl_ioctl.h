/* SPDX-License-Identifier: GPL-2.0 */
/*
 * crc32_pl_ioctl.h -- user/kernel interface of the PL CRC32 accelerator
 *
 * Shell:
 *   cat file > /dev/crc32pl      # O_TRUNC clears the CRC, data is streamed by DMA
 *   cat /dev/crc32pl             # -> "crc32=0xCBF43926 bytes=9 hw_cycles=..."
 * C:
 *   fd = open("/dev/crc32pl", O_RDWR);
 *   ioctl(fd, CRC32PL_IOC_CLEAR);
 *   write(fd, buf, len);  ... (any number of writes, any lengths)
 *   ioctl(fd, CRC32PL_IOC_GET, &res);   // waits for the last DMA transfer
 */
#ifndef CRC32_PL_IOCTL_H
#define CRC32_PL_IOCTL_H

#ifdef __KERNEL__
#include <linux/types.h>
#include <linux/ioctl.h>
#else
#include <stdint.h>
#include <sys/ioctl.h>
typedef uint32_t __u32;
typedef uint64_t __u64;
#endif

/* CRC32 IP registers (crc32_axis_top) */
#define CRC_REG_CTRL        0x00    /* [0] CLEAR  [1] IRQ_EN          */
#define CRC_REG_STATUS      0x04    /* [0] BUSY   [1] DONE (W1C)      */
#define CRC_REG_RESULT      0x08
#define CRC_REG_BYTES       0x0C
#define CRC_REG_BEATS       0x10
#define CRC_REG_CYCLES      0x14
#define CRC_REG_ID          0x18
#define CRC_ID_VALUE        0x43524333u   /* "CRC3" */
#define CRC_CTRL_CLEAR      (1u << 0)
#define CRC_CTRL_IRQ_EN     (1u << 1)
#define CRC_ST_BUSY         (1u << 0)
#define CRC_ST_DONE         (1u << 1)

/* AXI DMA (simple mode) MM2S registers */
#define DMA_MM2S_DMACR      0x00    /* [0] RS  [2] Reset                */
#define DMA_MM2S_DMASR      0x04    /* [0] Halted [1] Idle [4..6] errors */
#define DMA_MM2S_SA         0x18
#define DMA_MM2S_LENGTH     0x28    /* writing starts the transfer      */
#define DMA_CR_RS           (1u << 0)
#define DMA_CR_RESET        (1u << 2)
#define DMA_SR_HALTED       (1u << 0)
#define DMA_SR_IDLE         (1u << 1)
#define DMA_SR_ERR_MASK     0x00000070u

struct crc32pl_result {
	__u32 crc;          /* CRC_REG_RESULT                               */
	__u32 bytes;        /* CRC_REG_BYTES (low 32 bits)                  */
	__u32 beats;        /* CRC_REG_BEATS                                */
	__u32 hw_cycles;    /* CRC_REG_CYCLES: PL clock cycles with data     */
	__u32 transfers;    /* number of DMA transfers since CLEAR          */
	__u32 chunk_size;   /* bytes per DMA transfer (driver setting)      */
	__u64 total_bytes;  /* 64-bit byte count kept by the driver         */
};

#define CRC32PL_IOC_MAGIC   'C'
#define CRC32PL_IOC_CLEAR   _IO(CRC32PL_IOC_MAGIC, 1)
#define CRC32PL_IOC_GET     _IOR(CRC32PL_IOC_MAGIC, 2, struct crc32pl_result)

#endif
