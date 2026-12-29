/*
 * Built-in IOMobileFramebuffer for SWEET: the ABL's continuous-splash
 * framebuffer (1080x2400 a8r8g8b8 in RAM, the panel scans it out by
 * itself) as the main display, driven by CoreAnimation's CPU renderer.
 *
 * IOMobileFramebuffer.framework (iOS 16.7) counts /arm-io children with
 * device_type "display-subsystem", waits for that many services matching
 * IOServiceMatching("IOMobileFramebuffer"), opens each with type 0 and
 * reads canvas-width/canvas-height from the service's provider. The class
 * here (AppleCLCD, an IOMobileFramebuffer) matches the /arm-io/disp0 nub.
 *
 * User client selectors used by CoreAnimation:
 *   3  GetLayerDefaultSurface [layer, ?] -> [IOSurface port name]
 *   4  SwapBegin -> [swap id]
 *   5  SwapEnd, struct 0x46c: +0x50 swap id, +0x54 IOSurface id per layer
 *      (4 layers), +0x64 rect a / +0xc4 rect b per layer (int x,y,w,h),
 *      +0x104 enabled layer mask
 *   6  SwapWait, 7 GetID, 8 GetDisplaySize -> [w, h],
 *   12 RequestPowerChange [state]: 0 = display off (backboardd, power
 *      button / auto-lock), else on. Off fades the panel out over a few
 *      vsyncs (halving each pixel) and keeps it black until on again;
 *      the panel itself stays powered (AMOLED black pixels are off).
 *   18 IsMainDisplay,
 *   28 GetDotPitch, 72 Enable/DisableNotifications [func, refcon, type, 0]
 * Everything else is accepted and logged once.
 *
 * SwapEnd copies the enabled layers' surfaces into the panel memory (no
 * scaling, CPU copy). Vsync (notification type 5) is a 60 Hz timer that
 * sends (count, mach_absolute_time, 0) as 32-bit halves to clients that
 * enabled it, through the port they registered (IOConnectSetNotificationPort).
 *
 * The panel memory itself is published as an IOSurface and returned as the
 * default framebuffer surface. The kernel text console keeps drawing over
 * the GUI by default: boot-arg sweetfb_noconsole=1 stops drawing it from
 * the first swap on (it still reaches the persistent log; panics draw).
 */
#include "SweetSurface.h"
extern void MiniIOSurfaceDrawn(SweetSurface *surface, uint64_t milliseconds);

extern "C" int sweet_console_muted;     /* osfmk/console/serial_console.c */

#if (defined(SWEET) || defined(LEMONADEP))
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/system.h>
#include <pexpert/pexpert.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <sys/proc.h>

extern "C" volatile int gSweetDisplayOff = 0;

enum {
	kSweetFBGetLayerDefaultSurface  = 3,
	kSweetFBSwapBegin               = 4,
	kSweetFBSwapEnd                 = 5,
	kSweetFBSwapWait                = 6,
	kSweetFBGetID                   = 7,
	kSweetFBGetDisplaySize          = 8,
	kSweetFBRequestPowerChange      = 12,
	kSweetFBIsMainDisplay           = 18,
	kSweetFBGetDotPitch             = 28,
	kSweetFBNotifications           = 72,
	kSweetFBGetCurrentAbsoluteTime  = 77,
	kSweetFBGetBlock                = 79,
};

#define SWEET_FB_SWAP_REC_SIZE          0x46c
#define SWEET_FB_LAYERS                 4
#define SWEET_FB_NOTIFY_TYPES           8
#define SWEET_FB_NOTIFY_VSYNC           5
#define SWEET_FB_VSYNC_US               16667
#define SWEET_FB_DOT_PITCH              458     /* ppi, as the iPhone X panel */
/*
 * The iOS userland only has status bar / layout data for real iPhone
 * screens (UIKit: "No status bar visual provider for screen", the red
 * rdar://45025538 bar for 360x800 points). The display is therefore
 * presented as the iPhone X panel, 1125x2436 (375x812 points @3x), and the
 * centered 1080x2400 part of it is shown on the 1080x2400 panel.
 * Boot-arg sweetfb_native=1 presents the real panel size instead.
 */
#define SWEET_FB_LOGICAL_W              1125
#define SWEET_FB_LOGICAL_H              2436
#define SWEET_FB_FORMAT_BGRA            0x42475241

class IOMobileFramebuffer : public IOService {
	OSDeclareDefaultStructors(IOMobileFramebuffer);
};

OSDefineMetaClassAndStructors(IOMobileFramebuffer, IOService);

class IOMobileFramebufferUserClient;

class AppleCLCD : public IOMobileFramebuffer {
	OSDeclareDefaultStructors(AppleCLCD);

	IOWorkLoop         *fWorkLoop;
	IOTimerEventSource *fVsync;
	thread_call_t       fVsyncCall;
	uint64_t            fVsyncDeadline;
	uint64_t            fVsyncPeriod;
	uint64_t            fVsyncCount;

	static void vsyncFired(OSObject *owner, IOTimerEventSource *sender);
	static void vsyncCallout(thread_call_param_t p0, thread_call_param_t p1);
	static void presentThreadEntry(void *arg, wait_result_t waitResult);
	static void copyHelperEntry(void *arg, wait_result_t waitResult);
	void publishModes(void);
	void armVsyncLocked(void);

public:
	uint64_t      fPhys;
	uint32_t      fWidth, fHeight, fRowBytes;
	uint32_t      fLogicalW, fLogicalH;     /* size reported to userland */
	int32_t       fOffX, fOffY;             /* logical origin of the panel */
	uintptr_t     fPixels;          /* kernel mapping of the panel memory */
	IOMemoryMap  *fMap;
	SweetSurface *fSurface;         /* the panel memory as an IOSurface */
	IOLock       *fLock;            /* swaps and client list */
	OSArray      *fClients;
	uint32_t      fSwapID;
	bool          fConsolePaused;
	uint8_t       fPending[SWEET_FB_SWAP_REC_SIZE];     /* latest swap, not yet shown */
	bool          fDirty;
	uint32_t      fFlushTicks;
	uint32_t      fRefreshHz;
	uint32_t      fVsyncUs;
	uint64_t      fFpsLastNs;
	uint32_t      fFpsFrames;
	uint32_t      fFpsCurrent;
	uint64_t      fStatLastNs;
	uint64_t      fStatPrevNs;
	uint32_t      fLastSwapCpu;
	uint32_t      fStatFrames;
	uint64_t      fStatWaitUs;
	uint64_t      fStatCopyUs;
	uint32_t      fStatMaxCopyUs;
	bool          fPowerOff;      /* RequestPowerChange(0) */
	uint32_t      fFadeStep;      /* fade-out steps done while off */
	/* 4-thread parallel panel copy */
	IOLock       *fCopyLock;
	uint32_t      fCopyThreads;
	uint32_t      fCopyHelpersStarted;
	uint32_t      fCopyHelpersBusy;
	uint64_t      fCopyGen;
	uintptr_t     fCopySrc;
	uint32_t      fCopySrcBpr;
	int32_t       fCopySx, fCopySy, fCopyDx, fCopyDy, fCopyW, fCopyH;

	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void addClient(IOMobileFramebufferUserClient *client);
	void removeClient(IOMobileFramebufferUserClient *client);
	void swap(const uint8_t *rec);
	void present(const uint8_t *rec);
};

OSDefineMetaClassAndStructors(AppleCLCD, IOMobileFramebuffer);

class IOMobileFramebufferUserClient : public IOUserClient {
	OSDeclareDefaultStructors(IOMobileFramebufferUserClient);

public:
	AppleCLCD          *fFB;
	task_t              fTask;
	mach_port_t         fPort;
	mach_port_t         fPorts[SWEET_FB_NOTIFY_TYPES];
	io_user_reference_t fFunc[SWEET_FB_NOTIFY_TYPES];
	io_user_reference_t fRefcon[SWEET_FB_NOTIFY_TYPES];

	bool initWithTask(task_t owningTask, void *securityID, UInt32 type) APPLE_KEXT_OVERRIDE;
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn registerNotificationPort(mach_port_t port, UInt32 type,
	    io_user_reference_t refCon) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
	void notify(uint32_t type, const uint64_t *values, uint32_t count);
};

OSDefineMetaClassAndStructors(IOMobileFramebufferUserClient, IOUserClient);

bool
AppleCLCD::start(IOService *provider)
{
	PE_Video video;

	if (!IOService::start(provider)) {
		return false;
	}
	PE_current_console(&video);
	fPhys = video.v_baseAddr;
	fWidth = (uint32_t)video.v_width;
	fHeight = (uint32_t)video.v_height;
	fRowBytes = (uint32_t)video.v_rowBytes;
	if (fPhys == 0 || fWidth == 0 || fHeight == 0 || fRowBytes < fWidth * 4) {
		IOLog("SWEET FB: no boot framebuffer\n");
		return false;
	}
	int native = 0;
	PE_parse_boot_argn("sweetfb_native", &native, sizeof(native));
	fLogicalW = fWidth;
	fLogicalH = fHeight;
	if (!native && fWidth <= SWEET_FB_LOGICAL_W && fHeight <= SWEET_FB_LOGICAL_H) {
		fLogicalW = SWEET_FB_LOGICAL_W;
		fLogicalH = SWEET_FB_LOGICAL_H;
	}
	fOffX = (int32_t)(fLogicalW - fWidth) / 2;
	fOffY = (int32_t)(fLogicalH - fHeight) / 2;
	fLock = IOLockAlloc();
	fClients = OSArray::withCapacity(4);
	fSurface = sweet_surface_create_physical(fPhys, fWidth, fHeight, fRowBytes, SWEET_FB_FORMAT_BGRA);
	fPixels = fSurface != NULL ? fSurface->kernelAddress() : 0;
	fWorkLoop = IOWorkLoop::workLoop();
	if (fLock == NULL || fClients == NULL || fPixels == 0 || fWorkLoop == NULL) {
		IOLog("SWEET FB: setup failed\n");
		OSSafeReleaseNULL(fSurface);    /* stays published: also held by the table */
		OSSafeReleaseNULL(fWorkLoop);
		return false;
	}
	fVsync = IOTimerEventSource::timerEventSource(this, &AppleCLCD::vsyncFired);
	if (fVsync == NULL || fWorkLoop->addEventSource(fVsync) != kIOReturnSuccess) {
		IOLog("SWEET FB: no vsync timer\n");
		return false;
	}
	uint32_t hz = 60;
	PE_parse_boot_argn("sweetfb_hz", &hz, sizeof(hz));
	if (hz == 0) hz = 60;
	if (hz > 120) hz = 120;
	fRefreshHz = hz;
	fFlushTicks = (hz >= 60) ? 1 : (60 / hz);
	fVsyncUs = 1000000u / hz;
	nanoseconds_to_absolutetime(1000000000ull / hz, &fVsyncPeriod);
	fVsyncDeadline = 0;
	fFpsLastNs = 0; fFpsFrames = 0; fFpsCurrent = 0;
	fStatLastNs = 0; fStatPrevNs = 0; fLastSwapCpu = 0; fStatFrames = 0; fStatWaitUs = 0; fStatCopyUs = 0; fStatMaxCopyUs = 0;
	fCopyLock = IOLockAlloc();
	fCopyThreads = 4;
	PE_parse_boot_argn("sweetfb_threads", &fCopyThreads, sizeof(fCopyThreads));
	if (fCopyThreads < 1) fCopyThreads = 1;
	if (fCopyThreads > 4) fCopyThreads = 4;
	fCopyHelpersStarted = 0;
	fCopyHelpersBusy = 0;
	fCopyGen = 0;

	for (uint32_t ti = 1; ti < fCopyThreads; ti++) {
		thread_t ht = THREAD_NULL;
		if (kernel_thread_start(&AppleCLCD::copyHelperEntry, this, &ht) == KERN_SUCCESS && ht != THREAD_NULL) {
			thread_deallocate(ht);
		}
	}

	fVsyncCall = thread_call_allocate(&AppleCLCD::vsyncCallout, this);
	if (fVsyncCall != NULL) {
		IOLockLock(fLock);
		armVsyncLocked();
		IOLockUnlock(fLock);
	} else {
		fVsync->setTimeoutUS(fVsyncUs);
	}

	setProperty(kIOUserClientClassKey, "IOMobileFramebufferUserClient");
	setProperty("external", false);
	setProperty("DisplayPipePlaneBaseAlignment", 64ULL, 32);
	publishModes();
	thread_t pt = THREAD_NULL;
	if (kernel_thread_start(&AppleCLCD::presentThreadEntry, this, &pt) == KERN_SUCCESS && pt != THREAD_NULL) {
		thread_deallocate(pt);
	}
	registerService();
	IOLog("SWEET FB: AppleCLCD %ux%u stride %u at 0x%llx, default surface %u, presented as %ux%u\n",
	    fWidth, fHeight, fRowBytes, fPhys, fSurface->id, fLogicalW, fLogicalH);
	return true;
}

static void
sweet_fb_set_num(OSDictionary *dict, const char *key, uint64_t val)
{
	OSNumber *n = OSNumber::withNumber(val, 32);
	if (n != NULL) {
		dict->setObject(key, n);
		n->release();
	}
}

void
AppleCLCD::publishModes(void)
{
	OSDictionary *timing = OSDictionary::withCapacity(8);
	OSDictionary *horiz = OSDictionary::withCapacity(4);
	OSDictionary *vert = OSDictionary::withCapacity(4);
	OSDictionary *color = OSDictionary::withCapacity(8);
	OSArray *timings = OSArray::withCapacity(1);
	OSArray *colors = OSArray::withCapacity(1);
	const uint32_t rate = fRefreshHz << 16; /* 16.16 fixed point */

	if (!timing || !horiz || !vert || !color || !timings || !colors) {
		OSSafeReleaseNULL(timing); OSSafeReleaseNULL(horiz); OSSafeReleaseNULL(vert);
		OSSafeReleaseNULL(color); OSSafeReleaseNULL(timings); OSSafeReleaseNULL(colors);
		return;
	}
	sweet_fb_set_num(color, "ID", 1);
	sweet_fb_set_num(color, "PixelEncoding", 0);
	sweet_fb_set_num(color, "Depth", 8);
	sweet_fb_set_num(color, "Colorimetry", 1);
	sweet_fb_set_num(color, "EOTF", 1);
	sweet_fb_set_num(color, "DynamicRange", 0);
	sweet_fb_set_num(color, "Score", 1);
	color->setObject("IsVirtual", kOSBooleanFalse);
	colors->setObject(color);

	sweet_fb_set_num(horiz, "Active", fLogicalW);
	sweet_fb_set_num(horiz, "Total", fLogicalW);
	sweet_fb_set_num(horiz, "SyncRate", rate);
	sweet_fb_set_num(horiz, "PreciseSyncRate", rate);
	sweet_fb_set_num(vert, "Active", fLogicalH);
	sweet_fb_set_num(vert, "Total", fLogicalH);
	sweet_fb_set_num(vert, "SyncRate", rate);
	sweet_fb_set_num(vert, "PreciseSyncRate", rate);

	sweet_fb_set_num(timing, "ID", 1);
	sweet_fb_set_num(timing, "Score", 1);
	timing->setObject("IsVirtual", kOSBooleanFalse);
	timing->setObject("IsOverscanned", kOSBooleanFalse);
	timing->setObject("HorizontalAttributes", horiz);
	timing->setObject("VerticalAttributes", vert);
	timing->setObject("ColorModes", colors);
	timings->setObject(timing);

	setProperty("TimingElements", timings);
	setProperty("ColorElements", colors);
	IOLog("SWEET FB: published TimingElements %ux%u @ %uHz (threads=%u)\n",
	    fLogicalW, fLogicalH, fRefreshHz, fCopyThreads);
	OSSafeReleaseNULL(timings); OSSafeReleaseNULL(colors); OSSafeReleaseNULL(timing);
	OSSafeReleaseNULL(horiz); OSSafeReleaseNULL(vert); OSSafeReleaseNULL(color);
}

void
AppleCLCD::armVsyncLocked(void)
{
	uint64_t now = mach_absolute_time();
	fVsyncDeadline += fVsyncPeriod;
	if (fVsyncDeadline <= now || fVsyncDeadline > now + 2 * fVsyncPeriod) {
		fVsyncDeadline = now + fVsyncPeriod;
	}
	thread_call_enter_delayed(fVsyncCall, fVsyncDeadline);
}

void
AppleCLCD::vsyncCallout(thread_call_param_t p0, thread_call_param_t p1 __unused)
{
	AppleCLCD *fb = (AppleCLCD *)p0;
	IOLockLock(fb->fLock);
	uint64_t now = fb->fVsyncDeadline ? fb->fVsyncDeadline : mach_absolute_time();
	uint64_t count = ++fb->fVsyncCount;
	uint64_t values[6] = {
		(uint32_t)now, (uint32_t)(now >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		(uint32_t)count, (uint32_t)(count >> 32),
	};
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(SWEET_FB_NOTIFY_VSYNC, values, 6);
	}
	bool doFade = fb->fPowerOff;
	uint32_t step = fb->fFadeStep;
	if (doFade && step <= 6) {
		fb->fFadeStep = step + 1;
	}
	fb->armVsyncLocked();
	IOLockUnlock(fb->fLock);
	if (doFade && step == 0) {
		/* Instant pure-write OLED clear (0.8ms); avoids slow WC read-modify-write curtain */
		bzero((void *)fb->fPixels, (size_t)fb->fHeight * fb->fRowBytes);
	}
}

void
AppleCLCD::copyHelperEntry(void *arg, wait_result_t waitResult __unused)
{
	AppleCLCD *fb = (AppleCLCD *)arg;
	IOLockLock(fb->fCopyLock);
	uint32_t idx = fb->fCopyHelpersStarted++;
	IOLockUnlock(fb->fCopyLock);
	uint64_t seen = 0;
	for (;;) {
		IOLockLock(fb->fCopyLock);
		while (fb->fCopyGen == seen) {
			IOLockSleep(fb->fCopyLock, &fb->fCopyGen, THREAD_UNINT);
		}
		seen = fb->fCopyGen;
		uintptr_t src = fb->fCopySrc;
		uint32_t sbpr = fb->fCopySrcBpr;
		int32_t sx = fb->fCopySx, sy = fb->fCopySy;
		int32_t dx = fb->fCopyDx, dy = fb->fCopyDy;
		int32_t w = fb->fCopyW, h = fb->fCopyH;
		uint32_t nth = fb->fCopyThreads;
		IOLockUnlock(fb->fCopyLock);

		int32_t y0 = (int32_t)((int64_t)h * (idx + 1) / nth);
		int32_t y1 = (int32_t)((int64_t)h * (idx + 2) / nth);
		size_t rowlen = (size_t)w * 4;
		for (int32_t y = y0; y < y1; y++) {
			memcpy((void *)(fb->fPixels + (uint64_t)(dy + y) * fb->fRowBytes + (uint64_t)dx * 4),
			    (const void *)(src + (uint64_t)(sy + y) * sbpr + (uint64_t)sx * 4),
			    rowlen);
		}
		IOLockLock(fb->fCopyLock);
		if (--fb->fCopyHelpersBusy == 0) {
			IOLockWakeup(fb->fCopyLock, &fb->fCopyHelpersBusy, true);
		}
		IOLockUnlock(fb->fCopyLock);
	}
}

void
AppleCLCD::vsyncFired(OSObject *owner, IOTimerEventSource *sender)
{
	AppleCLCD *fb = (AppleCLCD *)owner;
	uint64_t now = mach_absolute_time();
	uint64_t count = ++fb->fVsyncCount;
	uint64_t values[6] = {
		(uint32_t)count, (uint32_t)(count >> 32),
		(uint32_t)now, (uint32_t)(now >> 32),
		0, 0,
	};

	IOLockLock(fb->fLock);
	for (unsigned int i = 0; i < fb->fClients->getCount(); i++) {
		IOMobileFramebufferUserClient *client =
		    (IOMobileFramebufferUserClient *)fb->fClients->getObject(i);
		client->notify(SWEET_FB_NOTIFY_VSYNC, values, 6);
	}
	if (fb->fPowerOff) {
		/* Fade out: halve every channel each vsync, then black, then idle. */
		uint32_t step = fb->fFadeStep;
		if (step <= 6) {
			fb->fFadeStep = step + 1;
		}
		IOLockUnlock(fb->fLock);
		if (step <= 6) {
			for (uint32_t y = 0; y < fb->fHeight; y++) {
				volatile uint32_t *row = (volatile uint32_t *)(fb->fPixels + (uint64_t)y * fb->fRowBytes);
				for (uint32_t x = 0; x < fb->fWidth; x++) {
					row[x] = step < 6 ? (row[x] >> 1) & 0x7f7f7f7f : 0;
				}
			}
		}
		sender->setTimeoutUS(fb->fVsyncUs);
		return;
	}
	IOLockUnlock(fb->fLock);
	sender->setTimeoutUS(fb->fVsyncUs);
}

void
AppleCLCD::presentThreadEntry(void *arg, __unused wait_result_t waitResult)
{
	AppleCLCD *fb = (AppleCLCD *)arg;
	uint8_t *rec = (uint8_t *)IOMallocData(SWEET_FB_SWAP_REC_SIZE);
	if (rec == NULL) return;
	for (;;) {
		IOLockLock(fb->fLock);
		while (!fb->fDirty || fb->fPowerOff) {
			IOLockSleep(fb->fLock, &fb->fDirty, THREAD_UNINT);
		}
		memcpy(rec, fb->fPending, SWEET_FB_SWAP_REC_SIZE);
		fb->fDirty = false;
		IOLockUnlock(fb->fLock);
		fb->present(rec);
	}
}

void
AppleCLCD::addClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	fClients->setObject(client);
	IOLockUnlock(fLock);
}

void
AppleCLCD::removeClient(IOMobileFramebufferUserClient *client)
{
	IOLockLock(fLock);
	unsigned int i = fClients->getNextIndexOfObject(client, 0);
	if (i != (unsigned int)-1) {
		fClients->removeObject(i);
	}
	IOLockUnlock(fLock);
}

static uint32_t
get32(const uint8_t *p, uint32_t off)
{
	uint32_t v;
	memcpy(&v, p + off, 4);
	return v;
}

static uint32_t sweet_fb_swaps_logged;
static uint64_t sweet_fb_swap_count;

/* Copy each enabled layer's surface into the panel memory (no scaling). */
/*
 * A swap only records the frame: copying 10 MB into the panel on every
 * swap (backboardd presents at 60 Hz) took the whole CPU. The vsync timer
 * shows the latest frame every fFlushTicks ticks (boot-arg sweetfb_hz,
 * default 10 Hz).
 */
void
AppleCLCD::swap(const uint8_t *rec)
{
	IOLockLock(fLock);
	memcpy(fPending, rec, SWEET_FB_SWAP_REC_SIZE);
	fLastSwapCpu = (uint32_t)cpu_number();
	fDirty = true;
	IOLockWakeup(fLock, &fDirty, true);
	IOLockUnlock(fLock);
	if ((++sweet_fb_swap_count % 1000) == 0) {
		IOLog("SWEET FB: %llu swaps\n", sweet_fb_swap_count);
	}
}


/* Crisp 5x7 bitmap digits + F,P,S drawn at 3x scale in top-center of panel */
static void
sweet_fb_draw_fps(uintptr_t pixels, uint32_t width, uint32_t height, uint32_t rowBytes, uint32_t fps)
{
	static const uint8_t glyphs[14][7] = {
		{0x0e,0x11,0x13,0x15,0x19,0x11,0x0e},
		{0x04,0x0c,0x04,0x04,0x04,0x04,0x0e},
		{0x0e,0x11,0x01,0x02,0x04,0x08,0x1f},
		{0x1f,0x02,0x04,0x02,0x01,0x11,0x0e},
		{0x02,0x06,0x0a,0x12,0x1f,0x02,0x02},
		{0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e},
		{0x06,0x08,0x10,0x1e,0x11,0x11,0x0e},
		{0x1f,0x01,0x02,0x04,0x08,0x08,0x08},
		{0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e},
		{0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c},
		{0x1f,0x10,0x10,0x1e,0x10,0x10,0x10},
		{0x1e,0x11,0x11,0x1e,0x10,0x10,0x10},
		{0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e},
		{0x00,0x00,0x00,0x00,0x00,0x00,0x00},
	};
	if (pixels == 0 || width < 300 || height < 100) return;
	if (fps > 999) fps = 999;
	uint8_t msg[7];
	int n = 0;
	if (fps >= 100) msg[n++] = (uint8_t)(fps / 100);
	if (fps >= 10)  msg[n++] = (uint8_t)((fps / 10) % 10);
	msg[n++] = (uint8_t)(fps % 10);
	msg[n++] = 13; msg[n++] = 10; msg[n++] = 11; msg[n++] = 12;
	const uint32_t scale = 3;
	const uint32_t x0 = (width - (uint32_t)n * 6 * scale) / 2;
	const uint32_t y0 = 28;
	const uint32_t bg = 0xff101418u;
	const uint32_t fg = (fps >= 55) ? 0xff22ff66u : (fps >= 35 ? 0xffffcc22u : 0xffff4444u);
	for (uint32_t dy = 0; dy < 7 * scale + 8; dy++) {
		uint32_t *row = (uint32_t *)(pixels + (uint64_t)(y0 - 4 + dy) * rowBytes);
		for (uint32_t dx = 0; dx < (uint32_t)n * 6 * scale + 8; dx++) {
			row[x0 - 4 + dx] = bg;
		}
	}
	for (int ci = 0; ci < n; ci++) {
		const uint8_t *g = glyphs[msg[ci]];
		for (uint32_t gy = 0; gy < 7; gy++) {
			for (uint32_t gx = 0; gx < 5; gx++) {
				if (!(g[gy] & (1u << (4 - gx)))) continue;
				for (uint32_t sy = 0; sy < scale; sy++) {
					uint32_t *row = (uint32_t *)(pixels + (uint64_t)(y0 + gy * scale + sy) * rowBytes);
					for (uint32_t sx = 0; sx < scale; sx++) {
						row[x0 + (uint32_t)ci * 6 * scale + gx * scale + sx] = fg;
					}
				}
			}
		}
	}
}

void
AppleCLCD::present(const uint8_t *rec)
{
	uint32_t mask = get32(rec, 0x104);


	if (!fConsolePaused) {
		int quiet = 0;
		fConsolePaused = true;
		if (PE_parse_boot_argn("sweetfb_noconsole", &quiet, sizeof(quiet)) && quiet != 0) {
			/* Not PE_initialize_console(kPEDisableScreen): its console switch
			 * writes the read-only-late cons_ops_index and panics. */
			sweet_console_muted = 1;
		}
	}

	for (uint32_t layer = 0; layer < SWEET_FB_LAYERS; layer++) {
		uint32_t id = get32(rec, 0x54 + 4 * layer);
		const uint8_t *a = rec + 0x64 + 16 * layer;
		const uint8_t *b = rec + 0xc4 + 16 * layer;
		int32_t sx = (int32_t)get32(a, 0), sy = (int32_t)get32(a, 4);
		int32_t dx = (int32_t)get32(b, 0), dy = (int32_t)get32(b, 4);
		int32_t w = (int32_t)get32(b, 8), h = (int32_t)get32(b, 12);

		if (!(mask & (1u << layer)) || id == 0) {
			continue;
		}
		SweetSurface *s = sweet_surface_copy(id);
		if (sweet_fb_swaps_logged < 16) {
			sweet_fb_swaps_logged++;
			IOLog("SWEET FB: swap %u layer %u surface %u %ux%u fmt 0x%x bpr %u a %d,%d %ux%u b %d,%d %dx%d\n",
			    get32(rec, 0x50), layer, id, s ? s->width : 0, s ? s->height : 0,
			    s ? s->pixelFormat : 0, s ? s->bytesPerRow : 0, sx, sy, get32(a, 8),
			    get32(a, 12), dx, dy, w, h);
		}
		if (s == NULL || s == fSurface) {
			OSSafeReleaseNULL(s);
			continue;
		}
			uint64_t t_wait0 = mach_absolute_time();
		if (s->drawn != 0) {
			MiniIOSurfaceDrawn(s, 50);
		}
			uint64_t t_wait_ns = 0;
			absolutetime_to_nanoseconds(mach_absolute_time() - t_wait0, &t_wait_ns);
			fStatWaitUs += t_wait_ns / 1000;
		uintptr_t src = s->kernelAddress();
		uint32_t bpe = s->bytesPerElement ? s->bytesPerElement : 4;
		if (w <= 0 || h <= 0) {
			w = (int32_t)s->width;
			h = (int32_t)s->height;
		}
		if (sx < 0 || sy < 0) {
			sx = sy = 0;
		}
		if (dx < 0 || dy < 0) {
			dx = dy = 0;
		}
		/* Logical (presented) display coordinates -> panel coordinates. */
		dx -= fOffX;
		dy -= fOffY;
		if (dx < 0) {
			sx -= dx;
			w += dx;
			dx = 0;
		}
		if (dy < 0) {
			sy -= dy;
			h += dy;
			dy = 0;
		}
		if (w > (int32_t)s->width - sx) {
			w = (int32_t)s->width - sx;
		}
		if (h > (int32_t)s->height - sy) {
			h = (int32_t)s->height - sy;
		}
		if (w > (int32_t)fWidth - dx) {
			w = (int32_t)fWidth - dx;
		}
		if (h > (int32_t)fHeight - dy) {
			h = (int32_t)fHeight - dy;
		}
		uint64_t last = (uint64_t)s->offset + (uint64_t)(sy + h - 1) * s->bytesPerRow +
		    (uint64_t)(sx + w) * 4;
		if (w <= 0 || h <= 0 || s->elementWidth != 1 || s->elementHeight != 1 ||
		    s->memory == NULL || last > s->memory->getLength()) {
			src = 0;
		}
		if (src != 0 && bpe == 4) {
				uint64_t t_cp0 = mach_absolute_time();
				uintptr_t sbase = src + s->offset;
				if (fCopyThreads > 1 && h >= 128 && fCopyHelpersStarted + 1 >= fCopyThreads) {
					IOLockLock(fCopyLock);
					fCopySrc = sbase;
					fCopySrcBpr = s->bytesPerRow;
					fCopySx = sx; fCopySy = sy;
					fCopyDx = dx; fCopyDy = dy;
					fCopyW = w; fCopyH = h;
					fCopyHelpersBusy = fCopyThreads - 1;
					fCopyGen++;
					IOLockWakeup(fCopyLock, &fCopyGen, false);
					IOLockUnlock(fCopyLock);

					int32_t y1 = (int32_t)((int64_t)h / fCopyThreads);
					size_t rowlen = (size_t)w * 4;
					for (int32_t y = 0; y < y1; y++) {
					memcpy((void *)(fPixels + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4),
						    (const void *)(sbase + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
						    rowlen);
					}
					IOLockLock(fCopyLock);
					while (fCopyHelpersBusy != 0) {
						IOLockSleep(fCopyLock, &fCopyHelpersBusy, THREAD_UNINT);
					}
					IOLockUnlock(fCopyLock);
				} else {
					size_t rowlen = (size_t)w * 4;
				for (int32_t y = 0; y < h; y++) {
					memcpy((void *)(fPixels + (uint64_t)(dy + y) * fRowBytes + (uint64_t)dx * 4),
						    (const void *)(sbase + (uint64_t)(sy + y) * s->bytesPerRow + (uint64_t)sx * 4),
						    rowlen);
					}
				}
				uint64_t t_cp_ns = 0;
				absolutetime_to_nanoseconds(mach_absolute_time() - t_cp0, &t_cp_ns);
				uint32_t cp_us = (uint32_t)(t_cp_ns / 1000);
				fStatCopyUs += cp_us;
				if (cp_us > fStatMaxCopyUs) fStatMaxCopyUs = cp_us;
			}
		s->release();
	}
	uint64_t now_ns = 0;
	absolutetime_to_nanoseconds(mach_absolute_time(), &now_ns);
	fFpsFrames++;
	if (fFpsLastNs == 0) {
		fFpsLastNs = now_ns;
	} else if (now_ns - fFpsLastNs >= 500000000ull) {
		fFpsCurrent = (uint32_t)((uint64_t)fFpsFrames * 1000000000ull / (now_ns - fFpsLastNs));
		fFpsFrames = 0;
		fFpsLastNs = now_ns;
	}
	if (fStatPrevNs != 0 && now_ns - fStatPrevNs > 250000000ull) {
		/* Reset window after idle pause so fps reflects true active cadence */
		fStatLastNs = now_ns; fStatFrames = 0; fStatWaitUs = 0; fStatCopyUs = 0; fStatMaxCopyUs = 0;
	}
	fStatPrevNs = now_ns;
	fStatFrames++;
	if (fStatLastNs == 0) {
		fStatLastNs = now_ns;
	} else if (now_ns - fStatLastNs >= 2000000000ull) {
		uint32_t n = fStatFrames ? fStatFrames : 1;
		uint32_t sfps = (uint32_t)((uint64_t)fStatFrames * 1000000000ull / (now_ns - fStatLastNs));
		IOLog("SWEET FB STATS: fps=%u frames=%u avg_wait=%lluus avg_copy=%lluus max_copy=%uus cpu=%u hz=%u th=%u\n",
		    sfps, fStatFrames, fStatWaitUs / n, fStatCopyUs / n, fStatMaxCopyUs, fLastSwapCpu, fRefreshHz, fCopyThreads);
		fStatFrames = 0; fStatWaitUs = 0; fStatCopyUs = 0; fStatMaxCopyUs = 0;
		fStatLastNs = now_ns;
	}
	sweet_fb_draw_fps(fPixels, fWidth, fHeight, fRowBytes, fFpsCurrent);
}

bool
IOMobileFramebufferUserClient::initWithTask(task_t owningTask, void *securityID, UInt32 type)
{
	if (!IOUserClient::initWithTask(owningTask, securityID, type)) {
		return false;
	}
	fTask = owningTask;
	return true;
}

bool
IOMobileFramebufferUserClient::start(IOService *provider)
{
	fFB = OSDynamicCast(AppleCLCD, provider);
	if (fFB == NULL || !IOUserClient::start(provider)) {
		return false;
	}
	fFB->addClient(this);
	return true;
}

IOReturn
IOMobileFramebufferUserClient::clientClose(void)
{
	if (fFB != NULL) {
		fFB->removeClient(this);
		IOLockLock(fFB->fLock);
		mach_port_t old = fPort;
		mach_port_t olds[SWEET_FB_NOTIFY_TYPES];
		fPort = MACH_PORT_NULL;
		for (uint32_t i = 0; i < SWEET_FB_NOTIFY_TYPES; i++) {
			olds[i] = fPorts[i];
			fPorts[i] = MACH_PORT_NULL;
		}
		IOLockUnlock(fFB->fLock);
		for (uint32_t i = 0; i < SWEET_FB_NOTIFY_TYPES; i++) {
			if (olds[i] != MACH_PORT_NULL) {
				if (olds[i] == old) old = MACH_PORT_NULL;
				releaseNotificationPort(olds[i]);
			}
		}
		if (old != MACH_PORT_NULL) {
			releaseNotificationPort(old);
		}
	}
	terminate();
	return kIOReturnSuccess;
}

IOReturn
IOMobileFramebufferUserClient::registerNotificationPort(mach_port_t port, UInt32 type,
    __unused io_user_reference_t refCon)
{
	mach_port_t old = MACH_PORT_NULL;
	IOLockLock(fFB->fLock);
	if (type < SWEET_FB_NOTIFY_TYPES) {
		old = fPorts[type];
		fPorts[type] = port;
	}
	if (fPort == MACH_PORT_NULL) {
		fPort = port;
	}
	IOLockUnlock(fFB->fLock);
	IOLog("SWEET FB: registerNotificationPort type=%u port=%p\n", (unsigned)type, (void *)port);
	if (old != MACH_PORT_NULL) {
		releaseNotificationPort(old);
	}
	return kIOReturnSuccess;
}

/* Called with the framebuffer lock held. */
void
IOMobileFramebufferUserClient::notify(uint32_t type, const uint64_t *values, uint32_t count)
{
	OSAsyncReference64 ref;

	mach_port_t p = (type < SWEET_FB_NOTIFY_TYPES && fPorts[type] != MACH_PORT_NULL) ? fPorts[type] : fPort;
	if (type >= SWEET_FB_NOTIFY_TYPES || fFunc[type] == 0 || p == MACH_PORT_NULL) {
		return;
	}
	bzero(ref, sizeof(ref));
	setAsyncReference64(ref, p, (mach_vm_address_t)fFunc[type], fRefcon[type], fTask);
	sendAsyncResult64WithOptions(ref, kIOReturnSuccess, (io_user_reference_t *)values, count,
	    kIOUserNotifyOptionCanDrop);
}

static uint64_t sweet_fb_logged;        /* selectors already logged (< 64) */

IOReturn
IOMobileFramebufferUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint64_t out[2] = { 0, 0 };
	uint32_t outCount = 0;

	switch (selector) {
	case kSweetFBGetLayerDefaultSurface:
		out[0] = sweet_surface_port_in_task(fFB->fSurface, fTask);
		outCount = 1;
		break;
	case kSweetFBSwapBegin:
		IOLockLock(fFB->fLock);
		out[0] = ++fFB->fSwapID;
		IOLockUnlock(fFB->fLock);
		outCount = 1;
		break;
	case kSweetFBSwapEnd: {
		uint8_t rec[SWEET_FB_SWAP_REC_SIZE];
		if (args->structureInputDescriptor != NULL ||
		    args->structureInputSize < SWEET_FB_SWAP_REC_SIZE) {
			ret = kIOReturnBadArgument;
			break;
		}
		memcpy(rec, args->structureInput, sizeof(rec));
		fFB->swap(rec);
		break;
	}
	case kSweetFBGetID:
		out[0] = 0;
		outCount = 1;
		break;
	case kSweetFBGetDisplaySize:
		out[0] = fFB->fLogicalW;
		out[1] = fFB->fLogicalH;
		outCount = 2;
		break;
	case kSweetFBIsMainDisplay:
		out[0] = 1;
		outCount = 1;
		break;
	case kSweetFBGetDotPitch:
		out[0] = SWEET_FB_DOT_PITCH;
		outCount = 1;
		break;
	case kSweetFBNotifications:
		if (args->scalarInputCount >= 3 && args->scalarInput[2] < SWEET_FB_NOTIFY_TYPES) {
			uint32_t type = (uint32_t)args->scalarInput[2];
			IOLockLock(fFB->fLock);
			fFunc[type] = args->scalarInput[0];
			fRefcon[type] = args->scalarInput[1];
			IOLockUnlock(fFB->fLock);
			char name[32];
			proc_selfname(name, sizeof(name));
			IOLog("SWEET FB: %s notifications type %u %s\n", name, type,
			    args->scalarInput[0] ? "on" : "off");
		}
		break;
	case kSweetFBRequestPowerChange:
		if (args->scalarInputCount >= 1) {
			bool off = args->scalarInput[0] == 0;
			IOLockLock(fFB->fLock);
			if (off != fFB->fPowerOff) {
				fFB->fPowerOff = off;
				fFB->fFadeStep = 0;
				fFB->fDirty = true;     /* on: redraw the latest frame */
			}
			IOLockUnlock(fFB->fLock);
			gSweetDisplayOff = off ? 1 : 0;
			IOLog("SWEET FB: display %s\n", off ? "off" : "on");
		}
		break;
	case kSweetFBGetCurrentAbsoluteTime:
		out[0] = mach_absolute_time();
		outCount = 1;
		break;
	case kSweetFBGetBlock: {
		static uint32_t gb_logged = 0;
		if (gb_logged < 8) {
			gb_logged++;
			IOLog("SWEET FB: GetBlock in0=0x%llx in1=0x%llx outSz=%u\n",
			    args->scalarInputCount > 0 ? args->scalarInput[0] : 0,
			    args->scalarInputCount > 1 ? args->scalarInput[1] : 0,
			    args->structureOutputSize);
		}
		if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
			bzero(args->structureOutput, args->structureOutputSize);
			if (args->scalarInputCount >= 1 && args->scalarInput[0] == 0x40 && args->structureOutputSize >= 12) {
				uint32_t ids[2] = { 1, 1 };
				memcpy((uint8_t *)args->structureOutput + 4, ids, sizeof(ids));
			}
		}
		return kIOReturnSuccess;
	}
	case kSweetFBSwapWait:
	default:
		break;
	}

	for (uint32_t i = 0; i < args->scalarOutputCount; i++) {
		args->scalarOutput[i] = i < outCount ? out[i] : 0;
	}
	if (args->structureOutputDescriptor == NULL && args->structureOutput != NULL) {
		bzero(args->structureOutput, args->structureOutputSize);
	}
	if (selector >= 64 || !(sweet_fb_logged & (1ULL << selector))) {
		if (selector < 64) {
			sweet_fb_logged |= 1ULL << selector;
		}
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("SWEET FB: %s sel %u in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    args->scalarInputCount, args->structureInputSize,
		    args->scalarOutputCount, args->structureOutputSize, ret);
	}
	return ret;
}
#endif /* SWEET */
