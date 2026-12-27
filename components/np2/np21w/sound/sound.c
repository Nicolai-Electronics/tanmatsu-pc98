/**
 * @file	sound.c
 * @brief	Implementation of the sound
 */

#include "compiler.h"
#include "sound.h"
#include "cpucore.h"
#include "pccore.h"
#include "iocore.h"
#include "sndcsec.h"
#include "beep.h"
#include "soundmng.h"
#if defined(SUPPORT_WAVEREC)
#include "common/wavefile.h"
#endif	/* defined(SUPPORT_WAVEREC) */

	SOUNDCFG	soundcfg;


#define	STREAM_CBMAX	16

typedef struct {
	void	*hdl;
	SOUNDCB	cbfn;
} CBTBL;

typedef struct {
	SINT32	*buffer;
	SINT32	*ptr;
	UINT	samples;
	UINT	reserve;
	UINT	remain;
#if defined(SUPPORT_WAVEREC)
	WAVEFILEH rec;
#endif	/* defined(SUPPORT_WAVEREC) */
	CBTBL	*cbreg;
	CBTBL	cb[STREAM_CBMAX];
} SNDSTREAM;

static	SNDSTREAM	sndstream;

/* Tanmatsu: profiling of the sound generation time per CPU core (see np2port.c) */
extern unsigned long np2prof_snd_cyc[2];
extern unsigned int np2prof_cycles(void);
extern int np2prof_core(void);

#if defined(SOUND_DEFER)
#if defined(SUPPORT_WAVEREC)
#error "SOUND_DEFER: the wave recorder does not render the deferred generators"
#endif
/*
 * Tanmatsu port: deferred rendering.
 * Normally every register write first renders the stream up to the current emulated time
 * (sound_sync), on the emulator task, so that the write takes effect at the right sample. The FM
 * synthesis of the YM2608 alone took about 9% of the emulator core this way. Generators registered
 * with sound_streamregist_deferred() (the YM2608 FM, SSG and rhythm parts, see opna.c) are not
 * rendered by sound_sync. Their register writes are queued instead, with the stream position the
 * write would have been rendered at (sound_defer), and the task that pulls the stream renders them
 * when it takes a chunk (sound_pcmlock), applying each write when it reaches its position. That
 * task runs on the other CPU core. The other generators (beep, ADPCM, PCM86, ...) are rendered as
 * before into the stream buffer; the deferred ones are added to the chunk afterwards. The result is
 * the same mix, sample for sample.
 * Queued writes are applied by the renderer only. While the audio task does not pull the stream
 * (paused, stopped), a write applies what is queued first and then itself, as before. Resetting the
 * stream discards the queue: the generators are reset after that. Positions are absolute sample
 * counts (snddefer.base is the position of sndstream.buffer[0]); differences are taken modulo 2^32.
 */
#define SNDEVENT_MAX	8192			/* power of 2 */

typedef struct {
	UINT32			pos;
	SOUNDDEFERFN	fn;
	void			*hdl;
	UINT16			a;
	UINT8			b;
	UINT8			c;
} SNDEVENT;

static struct {
	BOOL		active;					/* chosen when the stream is reset (np2port_sound_defer) */
	CBTBL		*cbreg;
	CBTBL		cb[STREAM_CBMAX];
	SNDEVENT	*event;
	UINT32		head;					/* next entry to write: emulator task, under SNDCSEC */
	UINT32		tail;					/* next entry to apply: renderer, under np2port_sndrender */
	UINT32		base;					/* position of sndstream.buffer[0]; under SNDCSEC */
	SINT32		*mix;					/* the chunk given to the audio task */
} snddefer;

/* applies all queued writes; with the renderer lock held */
static void deferflush(void) {

	UINT32			head;
	const SNDEVENT	*e;

	head = __atomic_load_n(&snddefer.head, __ATOMIC_ACQUIRE);
	while (snddefer.tail != head) {
		e = snddefer.event + (snddefer.tail & (SNDEVENT_MAX - 1));
		e->fn(e->hdl, e->a, e->b, e->c);
		__atomic_store_n(&snddefer.tail, snddefer.tail + 1, __ATOMIC_RELEASE);
	}
}

/* renders the deferred generators for count samples from position pos into pcm (adding to it),
 * applying the writes of the queue (up to head) that are due; with the renderer lock held */
static void deferrender(SINT32 *pcm, UINT32 pos, UINT count, UINT32 head) {

	const UINT32	end = pos + count;
	const SNDEVENT	*e;
	const CBTBL		*cb;
	UINT			n;
	unsigned int	t0;

	t0 = np2prof_cycles();
	while (1) {
		e = NULL;
		while (snddefer.tail != head) {
			e = snddefer.event + (snddefer.tail & (SNDEVENT_MAX - 1));
			if ((SINT32)(e->pos - pos) > 0) {
				break;
			}
			e->fn(e->hdl, e->a, e->b, e->c);
			__atomic_store_n(&snddefer.tail, snddefer.tail + 1, __ATOMIC_RELEASE);
			e = NULL;
		}
		if (pos == end) {
			break;
		}
		n = end - pos;
		if ((e != NULL) && ((SINT32)(e->pos - end) < 0)) {
			n = e->pos - pos;
		}
		for (cb = snddefer.cb; cb < snddefer.cbreg; cb++) {
			cb->cbfn(cb->hdl, pcm, n);
		}
		pcm += n * 2;
		pos += n;
	}
	np2prof_snd_cyc[np2prof_core()] += np2prof_cycles() - t0;
}

static BOOL deferredhdl(const void *hdl) {

	const CBTBL	*cb;

	for (cb = snddefer.cb; cb < snddefer.cbreg; cb++) {
		if (cb->hdl == hdl) {
			return(TRUE);
		}
	}
	return(FALSE);
}

void sound_streamregist_deferred(void *hdl, SOUNDCB cbfn) {

	if (!snddefer.active) {
		sound_streamregist(hdl, cbfn);
		return;
	}
	if ((cbfn) && (snddefer.cbreg < (snddefer.cb + STREAM_CBMAX))) {
		np2port_sndrender_enter();
		snddefer.cbreg->hdl = hdl;
		snddefer.cbreg->cbfn = cbfn;
		snddefer.cbreg++;
		np2port_sndrender_leave();
	}
}

BOOL sound_defer(void *hdl, SOUNDDEFERFN fn, UINT a, UINT b, UINT c, BOOL nosync) {

	SNDEVENT	*e;

	if ((!snddefer.active) || (!deferredhdl(hdl))) {
		return(FALSE);
	}
	while (1) {
		if (!np2port_sound_playing()) {
			/* nobody renders now: the caller applies the write, after the queued ones */
			if (__atomic_load_n(&snddefer.tail, __ATOMIC_ACQUIRE) != snddefer.head) {
				np2port_sndrender_enter();
				deferflush();
				np2port_sndrender_leave();
			}
			return(FALSE);
		}
		if (!nosync) {
			sound_sync();
		}
		SNDCSEC_ENTER;
		if ((snddefer.head - __atomic_load_n(&snddefer.tail, __ATOMIC_ACQUIRE)) < SNDEVENT_MAX) {
			e = snddefer.event + (snddefer.head & (SNDEVENT_MAX - 1));
			e->pos = snddefer.base + (UINT32)((sndstream.ptr - sndstream.buffer) / 2);
			e->fn = fn;
			e->hdl = hdl;
			e->a = (UINT16)a;
			e->b = (UINT8)b;
			e->c = (UINT8)c;
			__atomic_store_n(&snddefer.head, snddefer.head + 1, __ATOMIC_RELEASE);
			SNDCSEC_LEAVE;
			return(TRUE);
		}
		SNDCSEC_LEAVE;
		np2port_sound_wait();			/* queue full: the next pull empties it */
	}
}
#endif	/* defined(SOUND_DEFER) */

static void streamreset(void) {

#if defined(SOUND_DEFER)
	np2port_sndrender_enter();
#endif
	SNDCSEC_ENTER;
	sndstream.ptr = sndstream.buffer;
	sndstream.remain = sndstream.samples + sndstream.reserve;
	sndstream.cbreg = sndstream.cb;
#if defined(SOUND_DEFER)
	snddefer.active = (snddefer.event != NULL) && (snddefer.mix != NULL) && np2port_sound_defer;
	snddefer.cbreg = snddefer.cb;
	snddefer.head = 0;
	snddefer.tail = 0;
	snddefer.base = 0;
#endif
	SNDCSEC_LEAVE;
#if defined(SOUND_DEFER)
	np2port_sndrender_leave();
#endif
}

static void streamprepare(UINT samples) {

	CBTBL	*cb;
	UINT	count;

	count = min(sndstream.remain, samples);
	if (count) {
		unsigned int t0 = np2prof_cycles();
		ZeroMemory(sndstream.ptr, count * 2 * sizeof(SINT32));
		cb = sndstream.cb;
		while(cb < sndstream.cbreg) {
			cb->cbfn(cb->hdl, sndstream.ptr, count);
			cb++;
		}
		sndstream.ptr += count * 2;
		sndstream.remain -= count;
		np2prof_snd_cyc[np2prof_core()] += np2prof_cycles() - t0;
	}
}


#if defined(SUPPORT_WAVEREC)
// ---- wave rec

/**
 * Starts recording
 * @param[in] lpFilename The filename
 * @retval SUCCESS If succeeded
 * @retval FAILURE If failed
 */
BRESULT sound_recstart(const OEMCHAR *lpFilename)
{
	WAVEFILEH rec;

	sound_recstop();
	if (sndstream.buffer == NULL)
	{
		return FAILURE;
	}
	rec = wavefile_create(lpFilename, soundcfg.rate, 16, 2);
	sndstream.rec = rec;
	if (rec)
	{
		return SUCCESS;
	}
	return FAILURE;
}

/**
 * Stops recording
 */
void sound_recstop(void)
{
	WAVEFILEH rec;

	rec = sndstream.rec;
	sndstream.rec = NULL;
	wavefile_close(rec);
}

/**
 * is recording?
 * @retval TRUE Yes
 */
BOOL sound_isrecording(void)
{
	return (sndstream.rec != NULL) ? TRUE : FALSE;
}

/**
 * write
 * @param[in] samples The count of samples
 */
static void streamfilewrite(UINT nSamples)
{
	UINT nCount;
	SINT32 buf32[2 * 512];
	CBTBL *cb;
	UINT8 buf[2 * 512][2];
	UINT r;
	UINT i;
	SINT32 nSample;

	while (nSamples)
	{
		nCount = min(nSamples, 512);
		memset(buf32, 0, nCount * 2 * sizeof(buf32[0]));
		cb = sndstream.cb;
		while (cb < sndstream.cbreg)
		{
			cb->cbfn(cb->hdl, buf32, nCount);
			cb++;
		}
		r = min(sndstream.remain, nCount);
		if (r)
		{
			memcpy(sndstream.ptr, buf32, r * 2 * sizeof(buf32[0]));
			sndstream.ptr += r * 2;
			sndstream.remain -= r;
		}
		for (i = 0; i < nCount * 2; i++)
		{
			nSample = buf32[i];
			if (nSample > 32767)
			{
				nSample = 32767;
			}
			else if (nSample < -32768)
			{
				nSample = -32768;
			}
			// little endianなので satuation_s16は使えない
			buf[i][0] = (UINT8)nSample;
			buf[i][1] = (UINT8)(nSample >> 8);
		}
		wavefile_write(sndstream.rec, buf, nCount * 2 * sizeof(buf[0]));
		nSamples -= nCount;
	}
}

/**
 * fill
 * @param[in] samples The count of samples
 */
static void filltailsample(UINT nCount)
{
	SINT32 *ptr;
	UINT nOrgSize;
	SINT32 nSampleL;
	SINT32 nSampleR;

	nCount = min(sndstream.remain, nCount);
	if (nCount)
	{
		ptr = sndstream.ptr;
		nOrgSize = (UINT)((ptr - sndstream.buffer) / 2);
		if (nOrgSize == 0)
		{
			nSampleL = 0;
			nSampleR = 0;
		}
		else
		{
			nSampleL = *(ptr - 2);
			nSampleR = *(ptr - 1);
		}
		sndstream.ptr += nCount * 2;
		sndstream.remain -= nCount;
		do
		{
			ptr[0] = nSampleL;
			ptr[1] = nSampleR;
			ptr += 2;
		} while (--nCount);
	}
}
#endif	/* defined(SUPPORT_WAVEREC) */


// ----

BRESULT sound_create(UINT rate, UINT ms) {

	UINT	samples;
	UINT	reserve;

	ZeroMemory(&sndstream, sizeof(sndstream));
	switch(rate) {
		case 11025:
		case 22050:
		case 44100:
		case 48000:
		case 88200:
		case 96000:
		case 176400:
		case 192000:
			break;

		default:
			// Shared WASAPI can use a system mix rate outside the preset list.
			if ((rate < 8000) || (rate > 384000) ||
			    (soundmng_getrate(0) != rate)) {
				return(FAILURE);
			}
			break;
	}
	samples = soundmng_create(rate, ms);
	if (samples == 0) {
		goto scre_err1;
	}
	soundmng_reset();

	soundcfg.rate = rate;
	sound_changeclock();

#if defined(SOUNDRESERVE)
	reserve = rate * SOUNDRESERVE / 1000;
#else
	reserve = 0;
#endif
	sndstream.buffer = (SINT32 *)_MALLOC((samples + reserve) * 2 
												* sizeof(SINT32), "stream");
	if (sndstream.buffer == NULL) {
		goto scre_err2;
	}
	sndstream.samples = samples;
	sndstream.reserve = reserve;
#if defined(SOUND_DEFER)
	/* without these, the deferred generators are rendered with the others (snddefer.active) */
	snddefer.event = (SNDEVENT *)_MALLOC(SNDEVENT_MAX * sizeof(SNDEVENT), "sndevent");
	snddefer.mix = (SINT32 *)_MALLOC(samples * 2 * sizeof(SINT32), "sndmix");
#endif

	SNDCSEC_INIT;
	streamreset();
	return(SUCCESS);

scre_err2:
	soundmng_destroy();

scre_err1:
	return(FAILURE);
}

void sound_destroy(void) {

	if (sndstream.buffer) {
#if defined(SUPPORT_WAVEREC)
		sound_recstop();
#endif	/* defined(SUPPORT_WAVEREC) */
		soundmng_stop();
		streamreset();
		soundmng_destroy();
		SNDCSEC_TERM;
		_MFREE(sndstream.buffer);
		sndstream.buffer = NULL;
#if defined(SOUND_DEFER)
		snddefer.active = FALSE;
		if (snddefer.event) {
			_MFREE(snddefer.event);
			snddefer.event = NULL;
		}
		if (snddefer.mix) {
			_MFREE(snddefer.mix);
			snddefer.mix = NULL;
		}
#endif
	}
}

void sound_reset(void) {

	if (sndstream.buffer) {
		soundmng_reset();
		streamreset();
		soundcfg.lastclock = CPU_CLOCK;
		beep_eventreset();
	}
}

void sound_changeclock(void) {

	UINT32	clk;
	UINT	hz;
	UINT	hzmax;

	if (sndstream.buffer == NULL) {
		return;
	}

	// とりあえず 25で割り切れる。
	clk = pccore.realclock / 25;
	hz = soundcfg.rate / 25;

	// で、クロック数に合せて調整。(64bit演算しろよな的)
	hzmax = (1 << (32 - 8)) / (clk >> 8);
	while(hzmax < hz) {
		clk = (clk + 1) >> 1;
		hz = (hz + 1) >> 1;
	}
	TRACEOUT(("hzbase/clockbase = %d/%d", hz, clk));
	soundcfg.hzbase = hz;
	soundcfg.clockbase = clk;
	soundcfg.minclock = 2 * clk / hz;
	soundcfg.lastclock = CPU_CLOCK;
}

void sound_streamregist(void *hdl, SOUNDCB cbfn) {

	if (sndstream.buffer) {
		if ((cbfn) &&
			(sndstream.cbreg < (sndstream.cb + STREAM_CBMAX))) {
			sndstream.cbreg->hdl = hdl;
			sndstream.cbreg->cbfn = cbfn;
			sndstream.cbreg++;
		}
	}
}

// ----

void sound_sync(void)
{

	UINT32	length;
	UINT32	clock;

	if (sndstream.buffer == NULL)
	{
		return;
	}

	clock = CPU_CLOCK + CPU_BASECLOCK - CPU_REMCLOCK;
	length = clock - soundcfg.lastclock;
	if (length < soundcfg.minclock)
	{
		return;
	}
	SNDCSEC_ENTER;
	length = clock - soundcfg.lastclock;
	if (length < soundcfg.minclock)
	{
		SNDCSEC_LEAVE;
		return;
	}
	length = (length * soundcfg.hzbase) / soundcfg.clockbase;
	if (length == 0)
	{
		SNDCSEC_LEAVE;
		return;
	}
#if defined(SUPPORT_WAVEREC)
	if (sndstream.rec)
	{
		streamfilewrite(length);
	}
	else
#endif	/* defined(SUPPORT_WAVEREC) */
		streamprepare(length);
	soundcfg.lastclock += length * soundcfg.clockbase / soundcfg.hzbase;
	beep_eventreset();
	SNDCSEC_LEAVE;

	soundcfg.writecount += length;
	if (soundcfg.writecount >= 100)
	{
		soundcfg.writecount = 0;
		soundmng_sync();
	}
}

static volatile int locks = 0;
static void streamnext(void);

const SINT32 *sound_pcmlock(void) {

const SINT32 *ret;

	if (locks) {
		TRACEOUT(("sound pcm lock: already locked"));
		return(NULL);
	}
	locks++;
	ret = sndstream.buffer;
	if (ret) {
#if defined(SOUND_DEFER)
		/* the renderer lock first, in the same order as streamreset: a stream reset cannot come
		 * between taking the queue position below and rendering the queue */
		np2port_sndrender_enter();
#endif
		SNDCSEC_ENTER;
		if (sndstream.remain > sndstream.reserve)
#if defined(SUPPORT_WAVEREC)
			if (sndstream.rec) {
				filltailsample(sndstream.remain - sndstream.reserve);
			}
			else
#endif	/* defined(SUPPORT_WAVEREC) */
		{
			streamprepare(sndstream.remain - sndstream.reserve);
			soundcfg.lastclock = CPU_CLOCK + CPU_BASECLOCK - CPU_REMCLOCK;
			beep_eventreset();
		}
#if defined(SOUND_DEFER)
		if (snddefer.active) {
			/* take the chunk out and move the stream on now, so that the emulator task is not held
			 * up while the deferred generators are rendered into the chunk */
			UINT32 pos = snddefer.base;
			UINT32 head = snddefer.head;
			CopyMemory(snddefer.mix, sndstream.buffer, sndstream.samples * 2 * sizeof(SINT32));
			streamnext();
			snddefer.base = pos + sndstream.samples;
			SNDCSEC_LEAVE;
			deferrender(snddefer.mix, pos, sndstream.samples, head);
			ret = snddefer.mix;
		}
		/* without deferral SNDCSEC stays held until sound_pcmunlock, as before */
		np2port_sndrender_leave();
#endif
	}
	else {
		locks--;
	}
	return(ret);
}

/* the first sndstream.samples samples were taken: move the ones after them to the start */
static void streamnext(void) {

	int		leng;

	leng = sndstream.reserve - sndstream.remain;
	if (leng > 0) {
		//CopyMemory(sndstream.buffer,
		//			sndstream.buffer + (sndstream.samples * 2),
		//									(sndstream.samples * 2));
		CopyMemory(sndstream.buffer,
					sndstream.buffer + (sndstream.samples * 2),
											leng * 2 * sizeof(SINT32));
	}
	sndstream.ptr = sndstream.buffer + (leng * 2);
//	sndstream.remain = sndstream.samples + sndstream.reserve - leng;
	sndstream.remain += sndstream.samples;
}

void sound_pcmunlock(const SINT32 *hdl) {

	if (hdl) {
#if defined(SOUND_DEFER)
		if (hdl == snddefer.mix) {		/* the stream was moved on by sound_pcmlock */
			locks--;
			return;
		}
#endif
		streamnext();
		SNDCSEC_LEAVE;
		locks--;
	}
}
