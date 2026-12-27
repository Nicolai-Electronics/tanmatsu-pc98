#include	"compiler.h"
#include	"cpucore.h"
#include	"pccore.h"
#include	"iocore.h"
#include	"memegc.h"
#include	"vram.h"


enum {
	EGCADDR_L		= 0,
	EGCADDR_H		= 1
};
#define	EGCADDR(a)	(a)



static	EGCQUAD		egc_src;
static	EGCQUAD		egc_data;

static const UINT planead[4] = {VRAM_B, VRAM_R, VRAM_G, VRAM_E};


static const UINT8 bytemask_u0[64] =	// dir:right by startbit + (len-1)*8
					{0x80, 0x40, 0x20, 0x10, 0x08, 0x04, 0x02, 0x01,
					 0xc0, 0x60, 0x30, 0x18, 0x0c, 0x06, 0x03, 0x01,
					 0xe0, 0x70, 0x38, 0x1c, 0x0e, 0x07, 0x03, 0x01,
					 0xf0, 0x78, 0x3c, 0x1e, 0x0f, 0x07, 0x03, 0x01,
					 0xf8, 0x7c, 0x3e, 0x1f, 0x0f, 0x07, 0x03, 0x01,
					 0xfc, 0x7e, 0x3f, 0x1f, 0x0f, 0x07, 0x03, 0x01,
					 0xfe, 0x7f, 0x3f, 0x1f, 0x0f, 0x07, 0x03, 0x01,
					 0xff, 0x7f, 0x3f, 0x1f, 0x0f, 0x07, 0x03, 0x01};

static const UINT8 bytemask_u1[8] =		// dir:right by length
					{0x80, 0xc0, 0xe0, 0xf0, 0xf8, 0xfc, 0xfe, 0xff};

static const UINT8 bytemask_d0[64] =	// dir:left by startbit + (len-1)*8
					{0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
					 0x03, 0x06, 0x0c, 0x18, 0x30, 0x60, 0xc0, 0x80,
					 0x07, 0x0e, 0x1c, 0x38, 0x70, 0xe0, 0xc0, 0x80,
					 0x0f, 0x1e, 0x3c, 0x78, 0xf0, 0xe0, 0xc0, 0x80,
					 0x1f, 0x3e, 0x7c, 0xf8, 0xf0, 0xe0, 0xc0, 0x80,
					 0x3f, 0x7e, 0xfc, 0xf8, 0xf0, 0xe0, 0xc0, 0x80,
					 0x7f, 0xfe, 0xfc, 0xf8, 0xf0, 0xe0, 0xc0, 0x80,
					 0xff, 0xfe, 0xfc, 0xf8, 0xf0, 0xe0, 0xc0, 0x80};

static const UINT8 bytemask_d1[8] =		// dir:left by length
					{0x01, 0x03, 0x07, 0x0f, 0x1f, 0x3f, 0x7f, 0xff};


void egcshift(void) {

	UINT8	src8, dst8;

	egc.remain = LOW12(egc.leng) + 1;
	egc.func = (egc.sft >> 12) & 1;
	if (!egc.func) {
		egc.inptr = egc.buf;
		egc.outptr = egc.buf;
	}
	else {
		egc.inptr = egc.buf + 4096/8 + 3;
		egc.outptr = egc.buf + 4096/8 + 3;
	}
	egc.srcbit = egc.sft & 0x0f;
	egc.dstbit = (egc.sft >> 4) & 0x0f;

	src8 = egc.srcbit & 0x07;
	dst8 = egc.dstbit & 0x07;
	if (src8 < dst8) {

// dir:inc
// ****---4 -------8 --------
// ******-- -4------ --8----- --
// 1st -> data[0] >> (dst - src)
// 2nd -> (data[0] << (8 - (dst - src))) | (data[1] >> (dst - src))

// dir:dec
//          -------- 8------- 6-----**
//      --- -----8-- -----6-- ---*****
// 1st -> data[0] << (dst - src)
// 2nd -> (data[0] >> (8 - (dst - src))) | (data[1] << (dst - src))

		egc.func += 2;
		egc.sft8bitr = dst8 - src8;
		egc.sft8bitl = 8 - egc.sft8bitr;
	}
	else if (src8 > dst8) {

// dir:inc
// ****---4 -------8 --------
// **---4-- -----8-- ------
// 1st -> (data[0] << (src - dst)) | (data[1] >> (8 - (src - dst))
// 2nd -> (data[0] << (src - dst)) | (data[1] >> (8 - (src - dst))

// dir:dec
//          -------- 8------- 3--*****
//             ----- ---8---- ---3--**
// 1st -> (data[0] >> (dst - src)) | (data[-1] << (8 - (src - dst))
// 2nd -> (data[0] >> (dst - src)) | (data[-1] << (8 - (src - dst))

		egc.func += 4;
		egc.sft8bitl = src8 - dst8;
		egc.sft8bitr = 8 - egc.sft8bitl;
	}
	egc.stack = 0;
}


static void MEMCALL egcsftb_upn_sub(UINT ext) {

	if (egc.dstbit >= 8) {
		egc.dstbit -= 8;
		egc.srcmask._b[ext] = 0;
		return;
	}
	if (egc.dstbit) {
		if ((egc.dstbit + egc.remain) >= 8) {
			egc.srcmask._b[ext] = bytemask_u0[egc.dstbit + (7*8)];
			egc.remain -= (8 - egc.dstbit);
			egc.dstbit = 0;
		}
		else {
			egc.srcmask._b[ext] = bytemask_u0[egc.dstbit +
														(egc.remain - 1) * 8];
			egc.remain = 0;
			egc.dstbit = 0;
		}
	}
	else {
		if (egc.remain >= 8) {
			egc.remain -= 8;
		}
		else {
			egc.srcmask._b[ext] = bytemask_u1[egc.remain - 1];
			egc.remain = 0;
		}
	}
	egc_src._b[0][ext] = egc.outptr[0];
	egc_src._b[1][ext] = egc.outptr[4];
	egc_src._b[2][ext] = egc.outptr[8];
	egc_src._b[3][ext] = egc.outptr[12];
	egc.outptr++;
}

static void MEMCALL egcsftb_dnn_sub(UINT ext) {

	if (egc.dstbit >= 8) {
		egc.dstbit -= 8;
		egc.srcmask._b[ext] = 0;
		return;
	}
	if (egc.dstbit) {
		if ((egc.dstbit + egc.remain) >= 8) {
			egc.srcmask._b[ext] = bytemask_d0[egc.dstbit + (7*8)];
			egc.remain -= (8 - egc.dstbit);
			egc.dstbit = 0;
		}
		else {
			egc.srcmask._b[ext] = bytemask_d0[egc.dstbit +
														(egc.remain - 1) * 8];
			egc.remain = 0;
			egc.dstbit = 0;
		}
	}
	else {
		if (egc.remain >= 8) {
			egc.remain -= 8;
		}
		else {
			egc.srcmask._b[ext] = bytemask_d1[egc.remain - 1];
			egc.remain = 0;
		}
	}
	egc_src._b[0][ext] = egc.outptr[0];
	egc_src._b[1][ext] = egc.outptr[4];
	egc_src._b[2][ext] = egc.outptr[8];
	egc_src._b[3][ext] = egc.outptr[12];
	egc.outptr--;
}


// ****---4 -------8 --------
// ******-- -4------ --8----- --
// 1st -> data[0] >> (dst - src)
// 2nd -> (data[0] << (8 - (dst - src))) | (data[1] >> (dst - src))

static void MEMCALL egcsftb_upr_sub(UINT ext) {

	if (egc.dstbit >= 8) {
		egc.dstbit -= 8;
		egc.srcmask._b[ext] = 0;
		return;
	}
	if (egc.dstbit) {
		if ((egc.dstbit + egc.remain) >= 8) {
			egc.srcmask._b[ext] = bytemask_u0[egc.dstbit + (7*8)];
			egc.remain -= (8 - egc.dstbit);
		}
		else {
			egc.srcmask._b[ext] = bytemask_u0[egc.dstbit +
														(egc.remain - 1) * 8];
			egc.remain = 0;
		}
		egc.dstbit = 0;
		egc_src._b[0][ext] = (egc.outptr[0] >> egc.sft8bitr);
		egc_src._b[1][ext] = (egc.outptr[4] >> egc.sft8bitr);
		egc_src._b[2][ext] = (egc.outptr[8] >> egc.sft8bitr);
		egc_src._b[3][ext] = (egc.outptr[12] >> egc.sft8bitr);
	}
	else {
		if (egc.remain >= 8) {
			egc.remain -= 8;
		}
		else {
			egc.srcmask._b[ext] = bytemask_u1[egc.remain - 1];
			egc.remain = 0;
		}
		egc_src._b[0][ext] = (egc.outptr[0] << egc.sft8bitl) |
							(egc.outptr[1] >> egc.sft8bitr);
		egc_src._b[1][ext] = (egc.outptr[4] << egc.sft8bitl) |
							(egc.outptr[5] >> egc.sft8bitr);
		egc_src._b[2][ext] = (egc.outptr[8] << egc.sft8bitl) |
							(egc.outptr[9] >> egc.sft8bitr);
		egc_src._b[3][ext] = (egc.outptr[12] << egc.sft8bitl) |
							(egc.outptr[13] >> egc.sft8bitr);
		egc.outptr++;
	}
}


//          -------- 8------- 6-----**
//      --- -----8-- -----6-- ---*****
// 1st -> data[0] << (dst - src)
// 2nd -> (data[0] >> (8 - (dst - src))) | (data[-1] << (dst - src))

static void MEMCALL egcsftb_dnr_sub(UINT ext) {

	if (egc.dstbit >= 8) {
		egc.dstbit -= 8;
		egc.srcmask._b[ext] = 0;
		return;
	}
	if (egc.dstbit) {
		if ((egc.dstbit + egc.remain) >= 8) {
			egc.srcmask._b[ext] = bytemask_d0[egc.dstbit + (7*8)];
			egc.remain -= (8 - egc.dstbit);
		}
		else {
			egc.srcmask._b[ext] = bytemask_d0[egc.dstbit +
														(egc.remain - 1) * 8];
			egc.remain = 0;
		}
		egc.dstbit = 0;
		egc_src._b[0][ext] = (egc.outptr[0] << egc.sft8bitr);
		egc_src._b[1][ext] = (egc.outptr[4] << egc.sft8bitr);
		egc_src._b[2][ext] = (egc.outptr[8] << egc.sft8bitr);
		egc_src._b[3][ext] = (egc.outptr[12] << egc.sft8bitr);
	}
	else {
		if (egc.remain >= 8) {
			egc.remain -= 8;
		}
		else {
			egc.srcmask._b[ext] = bytemask_d1[egc.remain - 1];
			egc.remain = 0;
		}
		egc.outptr--;
		egc_src._b[0][ext] = (egc.outptr[1] >> egc.sft8bitl) |
							(egc.outptr[0] << egc.sft8bitr);
		egc_src._b[1][ext] = (egc.outptr[5] >> egc.sft8bitl) |
							(egc.outptr[4] << egc.sft8bitr);
		egc_src._b[2][ext] = (egc.outptr[9] >> egc.sft8bitl) |
							(egc.outptr[8] << egc.sft8bitr);
		egc_src._b[3][ext] = (egc.outptr[13] >> egc.sft8bitl) |
							(egc.outptr[12] << egc.sft8bitr);
	}
}


// ****---4 -------8 --------
// **---4-- -----8-- ------
// 1st -> (data[0] << (src - dst)) | (data[1] >> (8 - (src - dst))
// 2nd -> (data[0] << (src - dst)) | (data[1] >> (8 - (src - dst))

static void MEMCALL egcsftb_upl_sub(UINT ext) {

	if (egc.dstbit >= 8) {
		egc.dstbit -= 8;
		egc.srcmask._b[ext] = 0;
		return;
	}
	if (egc.dstbit) {
		if ((egc.dstbit + egc.remain) >= 8) {
			egc.srcmask._b[ext] = bytemask_u0[egc.dstbit + (7*8)];
			egc.remain -= (8 - egc.dstbit);
			egc.dstbit = 0;
		}
		else {
			egc.srcmask._b[ext] = bytemask_u0[egc.dstbit +
														(egc.remain - 1) * 8];
			egc.remain = 0;
			egc.dstbit = 0;
		}
	}
	else {
		if (egc.remain >= 8) {
			egc.remain -= 8;
		}
		else {
			egc.srcmask._b[ext] = bytemask_u1[egc.remain - 1];
			egc.remain = 0;
		}
	}
	egc_src._b[0][ext] = (egc.outptr[0] << egc.sft8bitl) |
						(egc.outptr[1] >> egc.sft8bitr);
	egc_src._b[1][ext] = (egc.outptr[4] << egc.sft8bitl) |
						(egc.outptr[5] >> egc.sft8bitr);
	egc_src._b[2][ext] = (egc.outptr[8] << egc.sft8bitl) |
						(egc.outptr[9] >> egc.sft8bitr);
	egc_src._b[3][ext] = (egc.outptr[12] << egc.sft8bitl) |
						(egc.outptr[13] >> egc.sft8bitr);
	egc.outptr++;
}


//          -------- 8------- 3--*****
//             ----- ---8---- ---3--**
// 1st -> (data[0] >> (dst - src)) | (data[-1] << (8 - (src - dst))
// 2nd -> (data[0] >> (dst - src)) | (data[-1] << (8 - (src - dst))

static void MEMCALL egcsftb_dnl_sub(UINT ext) {

	if (egc.dstbit >= 8) {
		egc.dstbit -= 8;
		egc.srcmask._b[ext] = 0;
		return;
	}
	if (egc.dstbit) {
		if ((egc.dstbit + egc.remain) >= 8) {
			egc.srcmask._b[ext] = bytemask_d0[egc.dstbit + (7*8)];
			egc.remain -= (8 - egc.dstbit);
			egc.dstbit = 0;
		}
		else {
			egc.srcmask._b[ext] = bytemask_d0[egc.dstbit +
														(egc.remain - 1) * 8];
			egc.remain = 0;
			egc.dstbit = 0;
		}
	}
	else {
		if (egc.remain >= 8) {
			egc.remain -= 8;
		}
		else {
			egc.srcmask._b[ext] = bytemask_d1[egc.remain - 1];
			egc.remain = 0;
		}
	}
	egc.outptr--;
	egc_src._b[0][ext] = (egc.outptr[1] >> egc.sft8bitl) |
						(egc.outptr[0] << egc.sft8bitr);
	egc_src._b[1][ext] = (egc.outptr[5] >> egc.sft8bitl) |
						(egc.outptr[4] << egc.sft8bitr);
	egc_src._b[2][ext] = (egc.outptr[9] >> egc.sft8bitl) |
						(egc.outptr[8] << egc.sft8bitr);
	egc_src._b[3][ext] = (egc.outptr[13] >> egc.sft8bitl) |
						(egc.outptr[12] << egc.sft8bitr);
}


static void MEMCALL egcsftb_upn0(UINT ext) {

	if (egc.stack < (UINT)(8 - egc.dstbit)) {
		egc.srcmask._b[ext] = 0;
		return;
	}
	egc.stack -= (8 - egc.dstbit);
	egcsftb_upn_sub(ext);
	if (!egc.remain) {
		egcshift();
	}
}

static void MEMCALL egcsftw_upn0(void) {

	if (egc.stack < (UINT)(16 - egc.dstbit)) {
		egc.srcmask.w = 0;
		return;
	}
	egc.stack -= (16 - egc.dstbit);
	egcsftb_upn_sub(EGCADDR_L);
	if (egc.remain) {
		egcsftb_upn_sub(EGCADDR_H);
		if (egc.remain) {
			return;
		}
	}
	else {
		egc.srcmask._b[EGCADDR_H] = 0;
	}
	egcshift();
}

static void MEMCALL egcsftb_dnn0(UINT ext) {

	if (egc.stack < (UINT)(8 - egc.dstbit)) {
		egc.srcmask._b[ext] = 0;
		return;
	}
	egc.stack -= (8 - egc.dstbit);
	egcsftb_dnn_sub(ext);
	if (!egc.remain) {
		egcshift();
	}
}

static void MEMCALL egcsftw_dnn0(void) {

	if (egc.stack < (UINT)(16 - egc.dstbit)) {
		egc.srcmask.w = 0;
		return;
	}
	egc.stack -= (16 - egc.dstbit);
	egcsftb_dnn_sub(EGCADDR_H);
	if (egc.remain) {
		egcsftb_dnn_sub(EGCADDR_L);
		if (egc.remain) {
			return;
		}
	}
	else {
		egc.srcmask._b[EGCADDR_L] = 0;
	}
	egcshift();
}


static void MEMCALL egcsftb_upr0(UINT ext) {		// dir:up srcbit < dstbit

	if (egc.stack < (UINT)(8 - egc.dstbit)) {
		egc.srcmask._b[ext] = 0;
		return;
	}
	egc.stack -= (8 - egc.dstbit);
	egcsftb_upr_sub(ext);
	if (!egc.remain) {
		egcshift();
	}
}

static void MEMCALL egcsftw_upr0(void) {			// dir:up srcbit < dstbit

	if (egc.stack < (UINT)(16 - egc.dstbit)) {
		egc.srcmask.w = 0;
		return;
	}
	egc.stack -= (16 - egc.dstbit);
	egcsftb_upr_sub(EGCADDR_L);
	if (egc.remain) {
		egcsftb_upr_sub(EGCADDR_H);
		if (egc.remain) {
			return;
		}
	}
	else {
		egc.srcmask._b[EGCADDR_H] = 0;
	}
	egcshift();
}

static void MEMCALL egcsftb_dnr0(UINT ext) {		// dir:up srcbit < dstbit

	if (egc.stack < (UINT)(8 - egc.dstbit)) {
		egc.srcmask._b[ext] = 0;
		return;
	}
	egc.stack -= (8 - egc.dstbit);
	egcsftb_dnr_sub(ext);
	if (!egc.remain) {
		egcshift();
	}
}

static void MEMCALL egcsftw_dnr0(void) {			// dir:up srcbit < dstbit

	if (egc.stack < (UINT)(16 - egc.dstbit)) {
		egc.srcmask.w = 0;
		return;
	}
	egc.stack -= (16 - egc.dstbit);
	egcsftb_dnr_sub(EGCADDR_H);
	if (egc.remain) {
		egcsftb_dnr_sub(EGCADDR_L);
		if (egc.remain) {
			return;
		}
	}
	else {
		egc.srcmask._b[EGCADDR_L] = 0;
	}
	egcshift();
}


static void MEMCALL egcsftb_upl0(UINT ext) {		// dir:up srcbit > dstbit

	if (egc.stack < (UINT)(8 - egc.dstbit)) {
		egc.srcmask._b[ext] = 0;
		return;
	}
	egc.stack -= (8 - egc.dstbit);
	egcsftb_upl_sub(ext);
	if (!egc.remain) {
		egcshift();
	}
}

static void MEMCALL egcsftw_upl0(void) {			// dir:up srcbit > dstbit

	if (egc.stack < (UINT)(16 - egc.dstbit)) {
		egc.srcmask.w = 0;
		return;
	}
	egc.stack -= (16 - egc.dstbit);
	egcsftb_upl_sub(EGCADDR_L);
	if (egc.remain) {
		egcsftb_upl_sub(EGCADDR_H);
		if (egc.remain) {
			return;
		}
	}
	else {
		egc.srcmask._b[EGCADDR_H] = 0;
	}
	egcshift();
}

static void MEMCALL egcsftb_dnl0(UINT ext) {		// dir:up srcbit > dstbit

	if (egc.stack < (UINT)(8 - egc.dstbit)) {
		egc.srcmask._b[ext] = 0;
		return;
	}
	egc.stack -= (8 - egc.dstbit);
	egcsftb_dnl_sub(ext);
	if (!egc.remain) {
		egcshift();
	}
}

static void MEMCALL egcsftw_dnl0(void) {			// dir:up srcbit > dstbit

	if (egc.stack < (UINT)(16 - egc.dstbit)) {
		egc.srcmask.w = 0;
		return;
	}
	egc.stack -= (16 - egc.dstbit);
	egcsftb_dnl_sub(EGCADDR_H);
	if (egc.remain) {
		egcsftb_dnl_sub(EGCADDR_L);
		if (egc.remain) {
			return;
		}
	}
	else {
		egc.srcmask._b[EGCADDR_L] = 0;
	}
	egcshift();
}


typedef void (MEMCALL * EGCSFTB)(UINT ext);
typedef void (MEMCALL * EGCSFTW)(void);

static const EGCSFTB egcsftb[6] = {
		egcsftb_upn0,	egcsftb_dnn0,
		egcsftb_upr0,	egcsftb_dnr0,
		egcsftb_upl0,	egcsftb_dnl0};

static const EGCSFTW egcsftw[6] = {
		egcsftw_upn0,	egcsftw_dnn0,
		egcsftw_upr0,	egcsftw_dnr0,
		egcsftw_upl0,	egcsftw_dnl0};



// ---------------------------------------------------------------------------

static void MEMCALL shiftinput_byte(UINT ext) {

	if (egc.stack <= 16) {
		if (egc.srcbit >= 8) {
			egc.srcbit -= 8;
		}
		else {
			egc.stack += (8 - egc.srcbit);
			egc.srcbit = 0;
		}
		if (!(egc.sft & 0x1000)) {
			egc.inptr++;
		}
		else {
			egc.inptr--;
		}
	}
	egc.srcmask._b[ext] = 0xff;
	(*egcsftb[egc.func])(ext);
}

/*
 * Tanmatsu port: the common case of shiftinput_incw()/shiftinput_decw() without the shifter machinery: a whole
 * word that passes unshifted. When nothing is buffered (stack == 0), source and destination are byte aligned
 * with no bit offset left (srcbit == dstbit == 0), the block has at least 16 bits to go (remain >= 16) and the
 * shifter is in the unshifted mode of the direction (func 0: up, func 1: down), the generic code below does
 * exactly this: the input pointer advances by a word (stack 0 -> 16); egcsftw_upn0()/egcsftw_dnn0() take the
 * 16 bits (stack -> 0) with two calls of egcsftb_upn_sub()/egcsftb_dnn_sub(), each of which copies one byte
 * per plane from the output pointer to egc_src, advances it and takes 8 from remain, leaving srcmask at
 * 0xffff; and egcshift() starts the next block when remain reaches 0. Whole-word VRAM to VRAM copies and
 * scrolls of games run through here (Touhou 4: about 3000 single word blocks per displayed frame for the
 * background tiles, and a 24 word block per scrolled line). hostsim (tools/hostsim) can check the claim on
 * every call: EGCFAST=verify.
 */
#define	EGC_SHIFTER_WHOLEWORD(fn)	\
	(((egc.stack | (UINT)egc.srcbit | (UINT)egc.dstbit | ((UINT)egc.func ^ (fn))) == 0) && (egc.remain >= 16))

#if defined(NP2_HOSTSIM)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int np2_egcfast_mode = -1;		/* 0: off, 1: on, 2: verify; -1: take it from the environment (EGCFAST) */
unsigned long np2_egcfast_hits[2];
static unsigned long egcfast_calls[2];
static void egcfast_report(void) {
	extern unsigned long long np2_egc_patcopy_verified;
	fprintf(stderr, "hostsim: EGC shifter shortcut mode %d: up %lu of %lu, down %lu of %lu word inputs; pattern copies verified: %llu\n",
	    np2_egcfast_mode, np2_egcfast_hits[0], egcfast_calls[0], np2_egcfast_hits[1], egcfast_calls[1], np2_egc_patcopy_verified);
}
static int egcfast_mode(void) {
	if (np2_egcfast_mode < 0) {
		const char *e = getenv("EGCFAST");
		np2_egcfast_mode = (e == NULL) ? 1 : (!strcmp(e, "verify") ? 2 : (!strcmp(e, "0") ? 0 : 1));
		atexit(egcfast_report);
	}
	return np2_egcfast_mode;
}
#define	EGCFAST_MODE()	egcfast_mode()
static void MEMCALL shiftinput_incw_generic(void);
static void MEMCALL shiftinput_decw_generic(void);
static void MEMCALL shiftinput_incw_fast(void);
static void MEMCALL shiftinput_decw_fast(void);
/* run the generic code, then the shortcut on the state before, and compare everything */
static void egcfast_verify(int down) {
	_EGC before = egc;
	_EGC generic;
	EGCQUAD src_before = egc_src;
	EGCQUAD src_generic;
	int rebase = 0;

	if (down) shiftinput_decw_generic(); else shiftinput_incw_generic();
	generic = egc;
	src_generic = egc_src;
	egc = before;
	egc_src = src_before;
	if (down) shiftinput_decw_fast(); else shiftinput_incw_fast();
	(void)rebase;
	if (memcmp(&generic, &egc, sizeof(egc)) != 0 || memcmp(&src_generic, &egc_src, sizeof(egc_src)) != 0) {
		fprintf(stderr, "egcfast verify FAILED (%s, sft %04x leng %04x ope %04x remain %u)\n", down ? "down" : "up",
		    before.sft, before.leng, before.ope, before.remain);
		abort();
	}
}
#else
#define	EGCFAST_MODE()	1
#endif

static INLINE void MEMCALL shiftinput_incw_fast(void) {

	const UINT8 *out = egc.outptr;

	egc.inptr += 2;
	egc.srcmask.w = 0xffff;
	egc_src.w[0] = LOADINTELWORD(out + 0);
	egc_src.w[1] = LOADINTELWORD(out + 4);
	egc_src.w[2] = LOADINTELWORD(out + 8);
	egc_src.w[3] = LOADINTELWORD(out + 12);
	egc.outptr += 2;
	egc.remain -= 16;
	if (!egc.remain) {
		egcshift();
	}
}

static INLINE void MEMCALL shiftinput_decw_fast(void) {

	const UINT8 *out = egc.outptr;

	egc.inptr -= 2;
	egc.srcmask.w = 0xffff;
	egc_src.w[0] = LOADINTELWORD(out - 1 + 0);
	egc_src.w[1] = LOADINTELWORD(out - 1 + 4);
	egc_src.w[2] = LOADINTELWORD(out - 1 + 8);
	egc_src.w[3] = LOADINTELWORD(out - 1 + 12);
	egc.outptr -= 2;
	egc.remain -= 16;
	if (!egc.remain) {
		egcshift();
	}
}

static void MEMCALL shiftinput_incw(void) {

#if defined(NP2_HOSTSIM)
	egcfast_calls[0]++;
#endif
	if (EGC_SHIFTER_WHOLEWORD(0) && EGCFAST_MODE()) {
#if defined(NP2_HOSTSIM)
		np2_egcfast_hits[0]++;
		if (np2_egcfast_mode == 2) {
			egcfast_verify(0);
			return;
		}
#endif
		shiftinput_incw_fast();
		return;
	}
#if defined(NP2_HOSTSIM)
	shiftinput_incw_generic();
}

static void MEMCALL shiftinput_incw_generic(void) {
#endif

	if (egc.stack <= 16) {
		egc.inptr += 2;
		if (egc.srcbit >= 8) {
			egc.outptr++;
		}
		egc.stack += (16 - egc.srcbit);
		egc.srcbit = 0;
	}
	egc.srcmask.w = 0xffff;
	(*egcsftw[egc.func])();
}

static void MEMCALL shiftinput_decw(void) {

#if defined(NP2_HOSTSIM)
	egcfast_calls[1]++;
#endif
	if (EGC_SHIFTER_WHOLEWORD(1) && EGCFAST_MODE()) {
#if defined(NP2_HOSTSIM)
		np2_egcfast_hits[1]++;
		if (np2_egcfast_mode == 2) {
			egcfast_verify(1);
			return;
		}
#endif
		shiftinput_decw_fast();
		return;
	}
#if defined(NP2_HOSTSIM)
	shiftinput_decw_generic();
}

static void MEMCALL shiftinput_decw_generic(void) {
#endif

	if (egc.stack <= 16) {
		egc.inptr -= 2;
		if (egc.srcbit >= 8) {
			egc.outptr--;
		}
		egc.stack += (16 - egc.srcbit);
		egc.srcbit = 0;
	}
	egc.srcmask.w = 0xffff;
	(*egcsftw[egc.func])();
}

#define	EGCOPE_SHIFTB											\
	do {														\
		if (egc.ope & 0x400) {									\
			egc.inptr[ 0] = (UINT8)value;						\
			egc.inptr[ 4] = (UINT8)value;						\
			egc.inptr[ 8] = (UINT8)value;						\
			egc.inptr[12] = (UINT8)value;						\
			shiftinput_byte(EGCADDR(ad & 1));					\
		}														\
	} while(0)

#define	EGCOPE_SHIFTW											\
	do {														\
		if (egc.ope & 0x400) {									\
			if (!(egc.sft & 0x1000)) {							\
				egc.inptr[ 0] = (UINT8)value;					\
				egc.inptr[ 1] = (UINT8)(value >> 8);			\
				egc.inptr[ 4] = (UINT8)value;					\
				egc.inptr[ 5] = (UINT8)(value >> 8);			\
				egc.inptr[ 8] = (UINT8)value;					\
				egc.inptr[ 9] = (UINT8)(value >> 8);			\
				egc.inptr[12] = (UINT8)value;					\
				egc.inptr[13] = (UINT8)(value >> 8);			\
				shiftinput_incw();								\
			}													\
			else {												\
				egc.inptr[-1] = (UINT8)value;					\
				egc.inptr[ 0] = (UINT8)(value >> 8);			\
				egc.inptr[ 3] = (UINT8)value;					\
				egc.inptr[ 4] = (UINT8)(value >> 8);			\
				egc.inptr[ 7] = (UINT8)value;					\
				egc.inptr[ 8] = (UINT8)(value >> 8);			\
				egc.inptr[11] = (UINT8)value;					\
				egc.inptr[12] = (UINT8)(value >> 8);			\
				shiftinput_decw();								\
			}													\
		}														\
	} while(0)

#define	EGCOPE_SHIFTW2											\
	do {														\
			if (!(egc.sft & 0x1000)) {							\
				egc.inptr[ 0] = (UINT8)value;					\
				egc.inptr[ 1] = (UINT8)(value >> 8);			\
				egc.inptr[ 4] = (UINT8)value;					\
				egc.inptr[ 5] = (UINT8)(value >> 8);			\
				egc.inptr[ 8] = (UINT8)value;					\
				egc.inptr[ 9] = (UINT8)(value >> 8);			\
				egc.inptr[12] = (UINT8)value;					\
				egc.inptr[13] = (UINT8)(value >> 8);			\
				shiftinput_incw();								\
			}													\
			else {												\
				egc.inptr[-1] = (UINT8)value;					\
				egc.inptr[ 0] = (UINT8)(value >> 8);			\
				egc.inptr[ 3] = (UINT8)value;					\
				egc.inptr[ 4] = (UINT8)(value >> 8);			\
				egc.inptr[ 7] = (UINT8)value;					\
				egc.inptr[ 8] = (UINT8)(value >> 8);			\
				egc.inptr[11] = (UINT8)value;					\
				egc.inptr[12] = (UINT8)(value >> 8);			\
				shiftinput_decw();								\
			}													\
	} while(0)

// ----

static const UINT8 data_00[8] = {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00};
static const UINT8 data_ff[8] = {0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};

static const EGCQUAD * MEMCALL ope_00(REG8 ope, UINT32 ad) {

	(void)ope;
	(void)ad;
	return((EGCQUAD *)data_00);
}

static const EGCQUAD * MEMCALL ope_0f(REG8 ope, UINT32 ad) {

	egc_data.d[0] = ~egc_src.d[0];
	egc_data.d[1] = ~egc_src.d[1];

	(void)ope;
	(void)ad;
	return(&egc_data);
}

static const EGCQUAD * MEMCALL ope_c0(REG8 ope, UINT32 ad) {

	EGCQUAD	dst;

	dst.w[0] = *(UINT16 *)(&mem[ad + VRAM_B]);
	dst.w[1] = *(UINT16 *)(&mem[ad + VRAM_R]);
	dst.w[2] = *(UINT16 *)(&mem[ad + VRAM_G]);
	dst.w[3] = *(UINT16 *)(&mem[ad + VRAM_E]);
	egc_data.d[0] = (egc_src.d[0] & dst.d[0]);
	egc_data.d[1] = (egc_src.d[1] & dst.d[1]);

	(void)ope;
	(void)ad;
	return(&egc_data);
}

static const EGCQUAD * MEMCALL ope_f0(REG8 ope, UINT32 ad) {

	(void)ope;
	(void)ad;
	return(&egc_src);
}

static const EGCQUAD * MEMCALL ope_fc(REG8 ope, UINT32 ad) {

	EGCQUAD	dst;

	dst.w[0] = *(UINT16 *)(&mem[ad + VRAM_B]);
	dst.w[1] = *(UINT16 *)(&mem[ad + VRAM_R]);
	dst.w[2] = *(UINT16 *)(&mem[ad + VRAM_G]);
	dst.w[3] = *(UINT16 *)(&mem[ad + VRAM_E]);
	egc_data.d[0] = egc_src.d[0];
	egc_data.d[0] |= ((~egc_src.d[0]) & dst.d[0]);
	egc_data.d[1] = egc_src.d[1];
	egc_data.d[1] |= ((~egc_src.d[1]) & dst.d[1]);

	(void)ope;
	(void)ad;
	return(&egc_data);
}

static const EGCQUAD * MEMCALL ope_ff(REG8 ope, UINT32 ad) {

	(void)ope;
	(void)ad;
	return((EGCQUAD *)data_ff);
}

static const EGCQUAD * MEMCALL ope_nd(REG8 ope, UINT32 ad) {

	EGCQUAD	pat;

	switch(egc.fgbg & 0x6000) {
		case 0x2000:
			pat.d[0] = egc.bgc.d[0];
			pat.d[1] = egc.bgc.d[1];
			break;

		case 0x4000:
			pat.d[0] = egc.fgc.d[0];
			pat.d[1] = egc.fgc.d[1];
			break;

		case 0x6000:
			pat.d[0] = egc.fgc.d[0];
			pat.d[1] = egc.bgc.d[1];
			break;


		default:
			if ((egc.ope & 0x0300) == 0x0100) {
				pat.d[0] = egc_src.d[0];
				pat.d[1] = egc_src.d[1];
			}
			else {
				pat.d[0] = egc.patreg.d[0];
				pat.d[1] = egc.patreg.d[1];
			}
			break;
	}

	egc_data.d[0] = 0;
	egc_data.d[1] = 0;
	if (ope & 0x80) {
		egc_data.d[0] |= (pat.d[0] & egc_src.d[0]);
		egc_data.d[1] |= (pat.d[1] & egc_src.d[1]);
	}
	if (ope & 0x40) {
		egc_data.d[0] |= ((~pat.d[0]) & egc_src.d[0]);
		egc_data.d[1] |= ((~pat.d[1]) & egc_src.d[1]);
	}
	if (ope & 0x08) {
		egc_data.d[0] |= (pat.d[0] & (~egc_src.d[0]));
		egc_data.d[1] |= (pat.d[1] & (~egc_src.d[1]));
	}
	if (ope & 0x04) {
		egc_data.d[0] |= ((~pat.d[0]) & (~egc_src.d[0]));
		egc_data.d[1] |= ((~pat.d[1]) & (~egc_src.d[1]));
	}
	(void)ad;
	return(&egc_data);
}

static const EGCQUAD * MEMCALL ope_np(REG8 ope, UINT32 ad) {

	EGCQUAD	dst;

	dst.w[0] = *(UINT16 *)(&mem[ad + VRAM_B]);
	dst.w[1] = *(UINT16 *)(&mem[ad + VRAM_R]);
	dst.w[2] = *(UINT16 *)(&mem[ad + VRAM_G]);
	dst.w[3] = *(UINT16 *)(&mem[ad + VRAM_E]);

	egc_data.d[0] = 0;
	egc_data.d[1] = 0;
	if (ope & 0x80) {
		egc_data.d[0] |= (egc_src.d[0] & dst.d[0]);
		egc_data.d[1] |= (egc_src.d[1] & dst.d[1]);
	}
	if (ope & 0x20) {
		egc_data.d[0] |= (egc_src.d[0] & (~dst.d[0]));
		egc_data.d[1] |= (egc_src.d[1] & (~dst.d[1]));
	}
	if (ope & 0x08) {
		egc_data.d[0] |= ((~egc_src.d[0]) & dst.d[0]);
		egc_data.d[1] |= ((~egc_src.d[1]) & dst.d[1]);
	}
	if (ope & 0x02) {
		egc_data.d[0] |= ((~egc_src.d[0]) & (~dst.d[0]));
		egc_data.d[1] |= ((~egc_src.d[1]) & (~dst.d[1]));
	}
	return(&egc_data);
}

static const EGCQUAD * MEMCALL ope_xx(REG8 ope, UINT32 ad) {

	EGCQUAD	pat;
	EGCQUAD	dst;

	switch(egc.fgbg & 0x6000) {
		case 0x2000:
			pat.d[0] = egc.bgc.d[0];
			pat.d[1] = egc.bgc.d[1];
			break;

		case 0x4000:
			pat.d[0] = egc.fgc.d[0];
			pat.d[1] = egc.fgc.d[1];
			break;

		case 0x6000:
			pat.d[0] = egc.fgc.d[0];
			pat.d[1] = egc.bgc.d[1];
			break;

		default:
			if ((egc.ope & 0x0300) == 0x0100) {
				pat.d[0] = egc_src.d[0];
				pat.d[1] = egc_src.d[1];
			}
			else {
				pat.d[0] = egc.patreg.d[0];
				pat.d[1] = egc.patreg.d[1];
			}
			break;
	}
	dst.w[0] = *(UINT16 *)(&mem[ad + VRAM_B]);
	dst.w[1] = *(UINT16 *)(&mem[ad + VRAM_R]);
	dst.w[2] = *(UINT16 *)(&mem[ad + VRAM_G]);
	dst.w[3] = *(UINT16 *)(&mem[ad + VRAM_E]);

	egc_data.d[0] = 0;
	egc_data.d[1] = 0;
	if (ope & 0x80) {
		egc_data.d[0] |= (pat.d[0] & egc_src.d[0] & dst.d[0]);
		egc_data.d[1] |= (pat.d[1] & egc_src.d[1] & dst.d[1]);
	}
	if (ope & 0x40) {
		egc_data.d[0] |= ((~pat.d[0]) & egc_src.d[0] & dst.d[0]);
		egc_data.d[1] |= ((~pat.d[1]) & egc_src.d[1] & dst.d[1]);
	}
	if (ope & 0x20) {
		egc_data.d[0] |= (pat.d[0] & egc_src.d[0] & (~dst.d[0]));
		egc_data.d[1] |= (pat.d[1] & egc_src.d[1] & (~dst.d[1]));
	}
	if (ope & 0x10) {
		egc_data.d[0] |= ((~pat.d[0]) & egc_src.d[0] & (~dst.d[0]));
		egc_data.d[1] |= ((~pat.d[1]) & egc_src.d[1] & (~dst.d[1]));
	}
	if (ope & 0x08) {
		egc_data.d[0] |= (pat.d[0] & (~egc_src.d[0]) & dst.d[0]);
		egc_data.d[1] |= (pat.d[1] & (~egc_src.d[1]) & dst.d[1]);
	}
	if (ope & 0x04) {
		egc_data.d[0] |= ((~pat.d[0]) & (~egc_src.d[0]) & dst.d[0]);
		egc_data.d[1] |= ((~pat.d[1]) & (~egc_src.d[1]) & dst.d[1]);
	}
	if (ope & 0x02) {
		egc_data.d[0] |= (pat.d[0] & (~egc_src.d[0]) & (~dst.d[0]));
		egc_data.d[1] |= (pat.d[1] & (~egc_src.d[1]) & (~dst.d[1]));
	}
	if (ope & 0x01) {
		egc_data.d[0] |= ((~pat.d[0]) & (~egc_src.d[0]) & (~dst.d[0]));
		egc_data.d[1] |= ((~pat.d[1]) & (~egc_src.d[1]) & (~dst.d[1]));
	}
	return(&egc_data);
}

typedef const EGCQUAD * (MEMCALL * OPEFN)(REG8 ope, UINT32 ad);

static const OPEFN opefn[256] = {
			ope_00, ope_xx, ope_xx, ope_np,
 			ope_xx, ope_nd, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_nd, ope_xx,
 			ope_np, ope_xx, ope_xx, ope_0f,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
			 ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
			 ope_xx, ope_xx, ope_xx, ope_xx,
			ope_np, ope_xx, ope_xx, ope_np,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_np, ope_xx, ope_xx, ope_np,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_nd, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_nd, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_nd, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_nd,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_nd, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_nd, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_nd, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_nd,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_c0, ope_xx, ope_xx, ope_np,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_np, ope_xx, ope_xx, ope_np,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_xx, ope_xx,
 			ope_xx, ope_xx, ope_xx, ope_xx,
			ope_f0, ope_xx, ope_xx, ope_np,
 			ope_xx, ope_nd, ope_xx, ope_xx,
			ope_xx, ope_xx, ope_nd, ope_xx,
 			ope_fc, ope_xx, ope_xx, ope_ff};


// ----

static const EGCQUAD * MEMCALL egc_opeb(UINT32 ad, REG8 value) {

	UINT	tmp;

	egc.mask2.w = egc.mask.w;
	switch(egc.ope & 0x1800) {
		case 0x0800:
			EGCOPE_SHIFTB;
			egc.mask2.w &= egc.srcmask.w;
			tmp = egc.ope & 0xff;
			return((*opefn[tmp])((REG8)tmp, ad & (~1)));

		case 0x1000:
			switch(egc.fgbg & 0x6000) {
				case 0x2000:
					return(&egc.bgc);

				case 0x4000:
					return(&egc.fgc);

				default:
					EGCOPE_SHIFTB;
					egc.mask2.w &= egc.srcmask.w;
					return(&egc_src);
			}
			break;

		default:
			tmp = value & 0xff;
			tmp = tmp | (tmp << 8);
			egc_data.w[0] = (UINT16)tmp;
			egc_data.w[1] = (UINT16)tmp;
			egc_data.w[2] = (UINT16)tmp;
			egc_data.w[3] = (UINT16)tmp;
			return(&egc_data);
	}
}

static const EGCQUAD * MEMCALL egc_opew(UINT32 ad, REG16 value) {

	UINT	tmp;

	egc.mask2.w = egc.mask.w;
	switch(egc.ope & 0x1800) {
		case 0x0800:
			EGCOPE_SHIFTW;
			egc.mask2.w &= egc.srcmask.w;
			tmp = egc.ope & 0xff;
			return((*opefn[tmp])((REG8)tmp, ad));

		case 0x1000:
	     EGCOPE_SHIFTW2;
            egc.mask2.w &= egc.srcmask.w;
			switch(egc.fgbg & 0x6000) {
				case 0x2000:
					return(&egc.bgc);
				case 0x4000:
					return(&egc.fgc);
				default:
					return(&egc.patreg);
			}
			break;

		default:
#if defined(BYTESEX_BIG)
			value = ((value >> 8) & 0xff) | ((value & 0xff) << 8);
#endif
			egc_data.w[0] = (UINT16)value;
			egc_data.w[1] = (UINT16)value;
			egc_data.w[2] = (UINT16)value;
			egc_data.w[3] = (UINT16)value;
			EGCOPE_SHIFTW2;
			egc.mask2.w &= egc.srcmask.w;
			return(&egc_data);
	}
}


// ----

REG8 MEMCALL egc_readbyte(UINT32 addr) {

	UINT32	ad;
	UINT	ext;

#if defined(VRAM_RELOCATED)
	/* Tanmatsu port: addr stays the guest address (for the plain read at the end); ad = offset in the plane + page */
	ad = LOW15(addr);
	if (gdcs.access) {
		ad += VRAM_STEP;
	}
#else
	if (gdcs.access) {
		addr += VRAM_STEP;
	}
	ad = VRAMADDRMASKEX(addr);
#endif
	ext = EGCADDR(addr & 1);
	egc.lastvram._b[0][ext] = mem[ad + VRAM_B];
	egc.lastvram._b[1][ext] = mem[ad + VRAM_R];
	egc.lastvram._b[2][ext] = mem[ad + VRAM_G];
	egc.lastvram._b[3][ext] = mem[ad + VRAM_E];

	// shift input
	if (!(egc.ope & 0x400)) {
		egc.inptr[0] = egc.lastvram._b[0][ext];
		egc.inptr[4] = egc.lastvram._b[1][ext];
		egc.inptr[8] = egc.lastvram._b[2][ext];
		egc.inptr[12] = egc.lastvram._b[3][ext];
		shiftinput_byte(ext);
	}

	if ((egc.ope & 0x0300) == 0x0100) {
		egc.patreg._b[0][ext] = mem[ad + VRAM_B];
		egc.patreg._b[1][ext] = mem[ad + VRAM_R];
		egc.patreg._b[2][ext] = mem[ad + VRAM_G];
		egc.patreg._b[3][ext] = mem[ad + VRAM_E];
	}
	if (!(egc.ope & 0x2000)) {
		int pl = (egc.fgbg >> 8) & 3;
		if (!(egc.ope & 0x400)) {
			return(egc_src._b[pl][ext]);
		}
		else {
			return(mem[ad + planead[pl]]);
		}
	}
#if defined(VRAM_RELOCATED)
	return((mem + VRAM_PLAINBIAS)[VRAM_PLAINOFS(addr) + (ad & VRAM_STEP)]);
#else
	return(mem[addr]);
#endif
}


void MEMCALL egc_writebyte(UINT32 addr, REG8 value) {

	UINT		ext;
const EGCQUAD	*data;
	addr = LOW15(addr);
	ext = EGCADDR(addr & 1);
	if (!gdcs.access) {
		gdcs.grphdisp |= 1;
		vramupdate[addr] |= 0x01;
	}
	else {
		gdcs.grphdisp |= 2;
		vramupdate[addr] |= 0x02;
		addr += VRAM_STEP;
	}
	if ((egc.ope & 0x0300) == 0x0200) {
		egc.patreg._b[0][ext] = mem[addr + VRAM_B];
		egc.patreg._b[1][ext] = mem[addr + VRAM_R];
		egc.patreg._b[2][ext] = mem[addr + VRAM_G];
		egc.patreg._b[3][ext] = mem[addr + VRAM_E];
	}

	data = egc_opeb(addr, value);
	if (egc.mask2._b[ext]) {
		if (!(egc.access & 1)) {
			mem[addr + VRAM_B] &= ~egc.mask2._b[ext];
			mem[addr + VRAM_B] |= data->_b[0][ext] & egc.mask2._b[ext];
		}
		if (!(egc.access & 2)) {
			mem[addr + VRAM_R] &= ~egc.mask2._b[ext];
			mem[addr + VRAM_R] |= data->_b[1][ext] & egc.mask2._b[ext];
		}
		if (!(egc.access & 4)) {
			mem[addr + VRAM_G] &= ~egc.mask2._b[ext];
			mem[addr + VRAM_G] |= data->_b[2][ext] & egc.mask2._b[ext];
		}
		if (!(egc.access & 8)) {
			mem[addr + VRAM_E] &= ~egc.mask2._b[ext];
			mem[addr + VRAM_E] |= data->_b[3][ext] & egc.mask2._b[ext];
		}
	}
}

REG16 MEMCALL egc_readword(UINT32 addr) {
/*	
	UINT32	ad;
	int pl;

	__ASSERT(!(addr & 1));
	if (gdcs.access) {
		addr += VRAM_STEP;
	}
	ad = VRAMADDRMASKEX(addr);
	egc.lastvram.w[0] = *(UINT16 *)(&mem[ad + VRAM_B]);
	egc.lastvram.w[1] = *(UINT16 *)(&mem[ad + VRAM_R]);
	egc.lastvram.w[2] = *(UINT16 *)(&mem[ad + VRAM_G]);
	egc.lastvram.w[3] = *(UINT16 *)(&mem[ad + VRAM_E]);

	// shift input
	pl = (egc.fgbg >> 8) & 3;
	if (!(egc.ope & 0x400)) {
		if (!(egc.sft & 0x1000)) {
			if(!(egc.ope & 0x2000)){
					egc.inptr[ 4*pl+0] = egc.lastvram._b[pl][EGCADDR_L];
					egc.inptr[ 4*pl+1] = egc.lastvram._b[pl][EGCADDR_L];
			}else{
			egc.inptr[ 0] = egc.lastvram._b[0][EGCADDR_L];
			egc.inptr[ 1] = egc.lastvram._b[0][EGCADDR_H];
			egc.inptr[ 4] = egc.lastvram._b[1][EGCADDR_L];
			egc.inptr[ 5] = egc.lastvram._b[1][EGCADDR_H];
			egc.inptr[ 8] = egc.lastvram._b[2][EGCADDR_L];
			egc.inptr[ 9] = egc.lastvram._b[2][EGCADDR_H];
			egc.inptr[12] = egc.lastvram._b[3][EGCADDR_L];
			egc.inptr[13] = egc.lastvram._b[3][EGCADDR_H];
			
			shiftinput_incw();
			}
		}else {
			egc.inptr[-1] = egc.lastvram._b[0][EGCADDR_L];
			egc.inptr[ 0] = egc.lastvram._b[0][EGCADDR_H];
			egc.inptr[ 3] = egc.lastvram._b[1][EGCADDR_L];
			egc.inptr[ 4] = egc.lastvram._b[1][EGCADDR_H];
			egc.inptr[ 7] = egc.lastvram._b[2][EGCADDR_L];
			egc.inptr[ 8] = egc.lastvram._b[2][EGCADDR_H];
			egc.inptr[11] = egc.lastvram._b[3][EGCADDR_L];
			egc.inptr[12] = egc.lastvram._b[3][EGCADDR_H];
			shiftinput_decw();
		}
	}

	if ((egc.ope & 0x0300) == 0x0100) {
		egc.patreg.d[0] = egc.lastvram.d[0];
		egc.patreg.d[1] = egc.lastvram.d[1];
	}
	if (!(egc.ope & 0x2000)) {

//		if (!(egc.ope & 0x400)) {
//			return(LOADINTELWORD(egc_src._b[pl]));
//		}
//		else {
			UINT temp0,temp1,temp2,temp_1,temp_2;
			UINT16 tempx;
			UINT32 temp;
			if(ad > 3)temp_2 =mem[ad -3 + planead[pl]];
			if(ad > 2)temp_1 =mem[ad -2 + planead[pl]];
			if(ad > 1)temp0 = mem[ad -1 + planead[pl]];
			temp1 = mem[ad -0 + planead[pl]];
			temp2 = mem[ad +1 + planead[pl]];
			if( ((egc.sft & 0xf0)>>4) < (egc.sft & 0xf)){//sftcopy1?
				temp = (temp_2 << 24)|(temp_1<<16)|(temp0 <<8)|(temp1);
				temp = (temp << (egc.sft & 0x0f) ) >> ((egc.sft & 0xf0)>>4);
				temp = temp >> 8;
				tempx = (temp & 0xff00)>>8;
				tempx |= (temp & 0xff)<<8;
				return tempx;
			}else{							//sftcopy
				temp = (temp0 <<16)|(temp1 <<8)|temp2;
				temp = (temp << (egc.sft & 0x0f) ) >> ((egc.sft & 0xf0)>>4);
				tempx = (temp & 0xff00)>>8;
				tempx |= (temp & 0xff)<<8;
				return tempx;
			}
//		}
	}
	{
		int fg1,fg2,fg4,fg8;
		UINT16 temp3;
		if(!(egc.access & 1))fg1 = (egc.fg&1)|(egc.fg&1)<<1|(egc.fg&1)<<2|(egc.fg&1)<<3|(egc.fg&1)<<4|(egc.fg&1)<<5|(egc.fg&1)<<6|(egc.fg&1)<<7; 
		if(!(egc.access & 1))fg2 = (egc.fg&2)|(egc.fg&2)<<1|(egc.fg&2)<<2|(egc.fg&2)<<3|(egc.fg&2)<<4|(egc.fg&2)<<5|(egc.fg&2)<<6|(egc.fg&2)<<7; 
		if(!(egc.access & 1))fg4 = (egc.fg&4)|(egc.fg&4)<<1|(egc.fg&4)<<2|(egc.fg&4)<<3|(egc.fg&4)<<4|(egc.fg&4)<<5|(egc.fg&4)<<6|(egc.fg&4)<<7; 
		if(!(egc.access & 1))fg8 = (egc.fg&8)|(egc.fg&8)<<1|(egc.fg&8)<<2|(egc.fg&8)<<3|(egc.fg&8)<<4|(egc.fg&8)<<5|(egc.fg&8)<<6|(egc.fg&8)<<7; 
            temp3  = *(UINT16 *)(&mem[ad + VRAM_B]) ^ fg1;
            temp3 |= *(UINT16 *)(&mem[ad + VRAM_R]) ^ fg2;
            temp3 |= *(UINT16 *)(&mem[ad + VRAM_G]) ^ fg4;
            temp3 |= *(UINT16 *)(&mem[ad + VRAM_E]) ^ fg8;
	        return (~temp3);
	}
//	return(LOADINTELWORD(mem + addr));*/

	
	UINT32	ad;


	__ASSERT(!(addr & 1));
#if defined(VRAM_RELOCATED)
	/* Tanmatsu port: as in egc_readbyte() */
	ad = LOW15(addr);
	if (gdcs.access) {
		ad += VRAM_STEP;
	}
#else
	if (gdcs.access) {
		addr += VRAM_STEP;
	}
	ad = VRAMADDRMASKEX(addr);
#endif
	egc.lastvram.w[0] = *(UINT16 *)(&mem[ad + VRAM_B]);
	egc.lastvram.w[1] = *(UINT16 *)(&mem[ad + VRAM_R]);
	egc.lastvram.w[2] = *(UINT16 *)(&mem[ad + VRAM_G]);
	egc.lastvram.w[3] = *(UINT16 *)(&mem[ad + VRAM_E]);

	// shift input
	if (!(egc.ope & 0x400)) {
		if (!(egc.sft & 0x1000)) {
			egc.inptr[ 0] = egc.lastvram._b[0][EGCADDR_L];
			egc.inptr[ 1] = egc.lastvram._b[0][EGCADDR_H];
			egc.inptr[ 4] = egc.lastvram._b[1][EGCADDR_L];
			egc.inptr[ 5] = egc.lastvram._b[1][EGCADDR_H];
			egc.inptr[ 8] = egc.lastvram._b[2][EGCADDR_L];
			egc.inptr[ 9] = egc.lastvram._b[2][EGCADDR_H];
			egc.inptr[12] = egc.lastvram._b[3][EGCADDR_L];
			egc.inptr[13] = egc.lastvram._b[3][EGCADDR_H];
			shiftinput_incw();
		}
		else {
			egc.inptr[-1] = egc.lastvram._b[0][EGCADDR_L];
			egc.inptr[ 0] = egc.lastvram._b[0][EGCADDR_H];
			egc.inptr[ 3] = egc.lastvram._b[1][EGCADDR_L];
			egc.inptr[ 4] = egc.lastvram._b[1][EGCADDR_H];
			egc.inptr[ 7] = egc.lastvram._b[2][EGCADDR_L];
			egc.inptr[ 8] = egc.lastvram._b[2][EGCADDR_H];
			egc.inptr[11] = egc.lastvram._b[3][EGCADDR_L];
			egc.inptr[12] = egc.lastvram._b[3][EGCADDR_H];
			shiftinput_decw();
		}
	}

	if ((egc.ope & 0x0300) == 0x0100) {
		egc.patreg.d[0] = egc.lastvram.d[0];
		egc.patreg.d[1] = egc.lastvram.d[1];
	}
	if (!(egc.ope & 0x2000)) {
		int pl = (egc.fgbg >> 8) & 3;
		if (!(egc.ope & 0x400)) {
			return(LOADINTELWORD(egc_src._b[pl]));
		}
		else {
			return(LOADINTELWORD(mem + ad + planead[pl]));
		}
	}
#if defined(VRAM_RELOCATED)
	/* addr is even (see the top): one load */
	return(*(UINT16 *)(mem + VRAM_PLAINBIAS + VRAM_PLAINOFS(addr) + (ad & VRAM_STEP)));
#else
	return(LOADINTELWORD(mem + addr));
#endif
	
}

void MEMCALL egc_writeword(UINT32 addr, REG16 value) {

const EGCQUAD	*data;

	__ASSERT(!(addr & 1));
	addr = LOW15(addr);
	if (!gdcs.access) {
		gdcs.grphdisp |= 1;
		*(UINT16 *)(vramupdate + addr) |= 0x0101;
	}
	else {
		gdcs.grphdisp |= 2;
		*(UINT16 *)(vramupdate + addr) |= 0x0202;
		addr += VRAM_STEP;
	}
	if ((egc.ope & 0x0300) == 0x0200) {
		egc.patreg.w[0] = *(UINT16 *)(&mem[addr + VRAM_B]);
		egc.patreg.w[1] = *(UINT16 *)(&mem[addr + VRAM_R]);
		egc.patreg.w[2] = *(UINT16 *)(&mem[addr + VRAM_G]);
		egc.patreg.w[3] = *(UINT16 *)(&mem[addr + VRAM_E]);
	}
	data = egc_opew(addr, value);
	if (egc.mask2.w == 0xffff) {	/* Tanmatsu port: nothing masked: plain stores (same result as below) */
		const UINT acc = egc.access;
		const UINT16 w0 = data->w[0], w1 = data->w[1], w2 = data->w[2], w3 = data->w[3];
		if (!(acc & 1)) {
			*(UINT16 *)(&mem[addr + VRAM_B]) = w0;
		}
		if (!(acc & 2)) {
			*(UINT16 *)(&mem[addr + VRAM_R]) = w1;
		}
		if (!(acc & 4)) {
			*(UINT16 *)(&mem[addr + VRAM_G]) = w2;
		}
		if (!(acc & 8)) {
			*(UINT16 *)(&mem[addr + VRAM_E]) = w3;
		}
	}
	else if (egc.mask2.w) {
		if (!(egc.access & 1)) {
			*(UINT16 *)(&mem[addr + VRAM_B]) &= ~egc.mask2.w;
			*(UINT16 *)(&mem[addr + VRAM_B]) |= data->w[0] & egc.mask2.w;
		}
		if (!(egc.access & 2)) {
			*(UINT16 *)(&mem[addr + VRAM_R]) &= ~egc.mask2.w;
			*(UINT16 *)(&mem[addr + VRAM_R]) |= data->w[1] & egc.mask2.w;
		}
		if (!(egc.access & 4)) {
			*(UINT16 *)(&mem[addr + VRAM_G]) &= ~egc.mask2.w;
			*(UINT16 *)(&mem[addr + VRAM_G]) |= data->w[2] & egc.mask2.w;
		}
		if (!(egc.access & 8)) {
			*(UINT16 *)(&mem[addr + VRAM_E]) &= ~egc.mask2.w;
			*(UINT16 *)(&mem[addr + VRAM_E]) |= data->w[3] & egc.mask2.w;
		}
	}
}


// ----

/* ---- Tanmatsu port: word copy through the pattern register, for idiom.c ----------------------------
 *
 * A game that restores background tiles from a clean copy elsewhere in the VRAM reads a word through the EGC
 * to load the pattern register from all four planes, and writes it to the destination:
 *     mov ax,es:[si] / mov es:[di],ax        with ope = 0x31xx, sft = 0, leng = 15
 * egc_patcopy_ready() tells whether, with the registers and the shifter as they are now, a word read at an
 * even address followed by a word write at an even address is exactly what egc_patcopy() does. It is then
 * also true after egc_patcopy(), so one test covers a run of copies.
 *
 * What the two accessors do in that state (memegc_rd16 -> egc_readword, memegc_wr16 -> egc_writeword):
 *  read:  lastvram = the four plane words; they go into the shifter (8 bytes at inptr = buf) and out again as
 *         egc_src (whole word, srcbit = dstbit = 0); remain 16 -> 0 calls egcshift(), which puts the shifter
 *         back where it was (remain = leng + 1 = 16, inptr = outptr = buf, func = 0, stack = 0);
 *         ope & 0x0300 == 0x0100: patreg = lastvram; ope & 0x2000: the value read is the word of the plane
 *         the address is in.
 *  write: update flags; ope & 0x1800 == 0x1000: the CPU word goes through the shifter the same way (the 8
 *         bytes at buf and egc_src are now the CPU word, four times), mask2 = mask & srcmask = 0xffff;
 *         fgbg & 0x6000 == 0: the data is patreg; every plane whose access bit is clear gets its word.
 * Both charge MEMWAIT_GRCG. */
int MEMCALL egc_patcopy_ready(void) {

	return((egc.ope & 0x3f00) == 0x3100 && (egc.fgbg & 0x6000) == 0 &&
		(egc.sft & 0x10ff) == 0 && LOW12(egc.leng) == 15 && egc.mask.w == 0xffff &&
		egc.remain == 16 && egc.stack == 0 && egc.func == 0 &&
		egc.srcbit == 0 && egc.dstbit == 0 &&
		egc.inptr == egc.buf && egc.outptr == egc.buf);
}

#if defined(NP2_HOSTSIM)
static REG16 MEMCALL egc_patcopy_fast(UINT32 saddr, UINT32 daddr);
unsigned long long np2_egc_patcopy_verified;

/* EGCFAST=verify: the two accessors on the same state, and everything they touch compared (also egc_src and
 * egc_data, which no save state and no state hash holds) */
REG16 MEMCALL egc_patcopy(UINT32 saddr, UINT32 daddr) {

	if (egcfast_mode() == 2) {
		typedef struct {
			_EGC egc; EGCQUAD src, data; UINT8 grphdisp; SINT32 clock; UINT16 upd; UINT16 pl[2][4]; REG16 value;
		} SNAP;
		static SNAP before, generic, fast;	/* static: no stale padding bytes on the stack */
		const UINT32 dad = LOW15(daddr);
		int i, pg;
#define	SNAP_TAKE(sn) do { \
			(sn).egc = egc; (sn).src = egc_src; (sn).data = egc_data; (sn).grphdisp = gdcs.grphdisp; \
			(sn).clock = CPU_REMCLOCK; (sn).upd = *(UINT16 *)(vramupdate + dad); \
			for (pg = 0; pg < 2; pg++) for (i = 0; i < 4; i++) (sn).pl[pg][i] = *(UINT16 *)(&mem[dad + pg * VRAM_STEP + planead[i]]); \
		} while (0)
#define	SNAP_PUT(sn) do { \
			egc = (sn).egc; egc_src = (sn).src; egc_data = (sn).data; gdcs.grphdisp = (sn).grphdisp; \
			CPU_REMCLOCK = (sn).clock; *(UINT16 *)(vramupdate + dad) = (sn).upd; \
			for (pg = 0; pg < 2; pg++) for (i = 0; i < 4; i++) *(UINT16 *)(&mem[dad + pg * VRAM_STEP + planead[i]]) = (sn).pl[pg][i]; \
		} while (0)
		SNAP_TAKE(before);
		before.value = 0;
		generic.value = memegc_rd16(saddr);
		memegc_wr16(daddr, generic.value);
		SNAP_TAKE(generic);
		SNAP_PUT(before);
		fast.value = egc_patcopy_fast(saddr, daddr);
		SNAP_TAKE(fast);
		if (memcmp(&generic, &fast, sizeof(SNAP)) != 0) {
			fprintf(stderr, "egc_patcopy verify FAILED (src %05x dst %05x, value %04x/%04x, clock %d/%d, egc %s, egc_src %s, egc_data %s, planes %s)\n",
			    (unsigned)saddr, (unsigned)daddr, (unsigned)generic.value, (unsigned)fast.value, (int)generic.clock, (int)fast.clock,
			    memcmp(&generic.egc, &fast.egc, sizeof(_EGC)) ? "differs" : "same",
			    memcmp(&generic.src, &fast.src, sizeof(EGCQUAD)) ? "differs" : "same",
			    memcmp(&generic.data, &fast.data, sizeof(EGCQUAD)) ? "differs" : "same",
			    memcmp(generic.pl, fast.pl, sizeof(fast.pl)) ? "differ" : "same");
			abort();
		}
		np2_egc_patcopy_verified++;
		return(fast.value);
#undef SNAP_TAKE
#undef SNAP_PUT
	}
	return(egc_patcopy_fast(saddr, daddr));
}

static REG16 MEMCALL egc_patcopy_fast(UINT32 saddr, UINT32 daddr) {
#else
REG16 MEMCALL egc_patcopy(UINT32 saddr, UINT32 daddr) {
#endif

	UINT32	ad;
	UINT16	p0, p1, p2, p3;
	UINT	acc;
	REG16	value;
	UINT8	lo, hi;

	__ASSERT(!(saddr & 1));
	__ASSERT(!(daddr & 1));
	CPU_REMCLOCK -= 2 * MEMWAIT_GRCG;

	/* egc_readword(saddr) */
#if defined(VRAM_RELOCATED)
	{
		/* Tanmatsu port: the planes are not at their guest addresses. ad = offset in the plane + page;
		 * the value read is the word of the plane the guest address is in (even address: one load).
		 * The page offset is computed without a branch: with "if (gdcs.access)" here the compiler
		 * makes two copies of the five loads. */
		const UINT32 page = (UINT32)(gdcs.access != 0) * VRAM_STEP;
		ad = LOW15(saddr) + page;
		p0 = *(UINT16 *)(&mem[ad + VRAM_B]);
		p1 = *(UINT16 *)(&mem[ad + VRAM_R]);
		p2 = *(UINT16 *)(&mem[ad + VRAM_G]);
		p3 = *(UINT16 *)(&mem[ad + VRAM_E]);
		value = *(UINT16 *)(mem + VRAM_PLAINBIAS + VRAM_PLAINOFS(saddr) + page);
	}
#else
	if (gdcs.access) {
		saddr += VRAM_STEP;
	}
	ad = VRAMADDRMASKEX(saddr);
	p0 = *(UINT16 *)(&mem[ad + VRAM_B]);
	p1 = *(UINT16 *)(&mem[ad + VRAM_R]);
	p2 = *(UINT16 *)(&mem[ad + VRAM_G]);
	p3 = *(UINT16 *)(&mem[ad + VRAM_E]);
	value = LOADINTELWORD(mem + saddr);
#endif

	/* egc_writeword(daddr, value) */
	ad = LOW15(daddr);
	if (!gdcs.access) {
		gdcs.grphdisp |= 1;
		*(UINT16 *)(vramupdate + ad) |= 0x0101;
	}
	else {
		gdcs.grphdisp |= 2;
		*(UINT16 *)(vramupdate + ad) |= 0x0202;
		ad += VRAM_STEP;
	}
	acc = egc.access;
	if (!(acc & 1)) {
		*(UINT16 *)(&mem[ad + VRAM_B]) = p0;
	}
	if (!(acc & 2)) {
		*(UINT16 *)(&mem[ad + VRAM_R]) = p1;
	}
	if (!(acc & 4)) {
		*(UINT16 *)(&mem[ad + VRAM_G]) = p2;
	}
	if (!(acc & 8)) {
		*(UINT16 *)(&mem[ad + VRAM_E]) = p3;
	}

	/* what the two accesses leave in the EGC */
	egc.lastvram.w[0] = p0;
	egc.lastvram.w[1] = p1;
	egc.lastvram.w[2] = p2;
	egc.lastvram.w[3] = p3;
	egc.patreg.d[0] = egc.lastvram.d[0];
	egc.patreg.d[1] = egc.lastvram.d[1];
	lo = (UINT8)value;
	hi = (UINT8)(value >> 8);
	egc.buf[ 0] = lo;
	egc.buf[ 1] = hi;
	egc.buf[ 4] = lo;
	egc.buf[ 5] = hi;
	egc.buf[ 8] = lo;
	egc.buf[ 9] = hi;
	egc.buf[12] = lo;
	egc.buf[13] = hi;
	egc_src.w[0] = LOADINTELWORD(egc.buf + 0);
	egc_src.w[1] = egc_src.w[0];
	egc_src.w[2] = egc_src.w[0];
	egc_src.w[3] = egc_src.w[0];
	egc.srcmask.w = 0xffff;
	egc.mask2.w = 0xffff;
	return(value);
}

REG8 MEMCALL memegc_rd8(UINT32 addr) {

	CPU_REMCLOCK -= MEMWAIT_GRCG;
	return(egc_readbyte(addr));
}

void MEMCALL memegc_wr8(UINT32 addr, REG8 value) {

	CPU_REMCLOCK -= MEMWAIT_GRCG;
	egc_writebyte(addr, value);
}

REG16 MEMCALL memegc_rd16(UINT32 addr) {

	CPU_REMCLOCK -= MEMWAIT_GRCG;
	if (!(addr & 1)) {
		return(egc_readword(addr));
	}
	else if (!(egc.sft & 0x1000)) {
		REG16 ret;
		ret = egc_readbyte(addr);
		ret |= egc_readbyte(addr+1) << 8;
		return(ret);
	}
	else {
		REG16 ret;
		ret = egc_readbyte(addr+1) << 8;
		ret |= egc_readbyte(addr);
		return(ret);
	}
}

void MEMCALL memegc_wr16(UINT32 addr, REG16 value) {

	CPU_REMCLOCK -= MEMWAIT_GRCG;
	if (!(addr & 1)) {
		egc_writeword(addr, value);
	}
	else if (!(egc.sft & 0x1000)) {
		egc_writebyte(addr, (REG8)value);
		egc_writebyte(addr+1, (REG8)(value >> 8));
	}
	else {
		egc_writebyte(addr+1, (REG8)(value >> 8));
		egc_writebyte(addr, (REG8)value);
	}
}

UINT32 MEMCALL memegc_rd32(UINT32 address){
	UINT32 r = (UINT32)memegc_rd16(address);
	r |= (UINT32)memegc_rd16(address+2) << 16;
	return r;
}

void MEMCALL memegc_wr32(UINT32 address, UINT32 value){
	memegc_wr16(address, (REG16)value);
	memegc_wr16(address+2, (REG16)(value >> 16));
}
