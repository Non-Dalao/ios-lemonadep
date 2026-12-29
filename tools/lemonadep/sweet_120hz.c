#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <objc/runtime.h>
#include <objc/message.h>

typedef struct {
	float minimum;
	float maximum;
	float preferred;
} sweet_frr_t;

static long (*orig_max_fps)(id, SEL);
static void (*orig_set_fps)(id, SEL, long);
static void (*orig_set_range)(id, SEL, sweet_frr_t);
static void (*orig_add_anim)(id, SEL, id, id);

static bool
same_types(const char *a, const char *b)
{
	if (!a || !b) return false;
	for (;;) {
		while (*a >= '0' && *a <= '9') a++;
		while (*b >= '0' && *b <= '9') b++;
		if (*a != *b) return false;
		if (*a == 0) return true;
		a++; b++;
	}
}

static long
hook_max_fps(id self, SEL _cmd)
{
	(void)self; (void)_cmd;
	return 120;
}

static void
hook_set_fps(id self, SEL _cmd, long fps)
{
	if (fps >= 20 && fps < 120) {
		fps = 120;
	}
	orig_set_fps(self, _cmd, fps);
}

static void
hook_set_range(id self, SEL _cmd, sweet_frr_t range)
{
	if (range.maximum == 0.0f || range.maximum >= 20.0f) {
		range.minimum = 80.0f;
		range.maximum = 120.0f;
		range.preferred = 120.0f;
	}
	orig_set_range(self, _cmd, range);
}

static void
hook_add_anim(id self, SEL _cmd, id anim, id key)
{
	if (anim != nil) {
		SEL s_get = sel_registerName("preferredFrameRateRange");
		SEL s_set = sel_registerName("setPreferredFrameRateRange:");
		Class cls = object_getClass(anim);
		if (cls && class_respondsToSelector(cls, s_get) && class_respondsToSelector(cls, s_set)) {
			sweet_frr_t asked = ((sweet_frr_t (*)(id, SEL))objc_msgSend)(anim, s_get);
			if (asked.maximum == 0.0f || (asked.maximum >= 20.0f && (asked.maximum < 120.0f || asked.minimum < 80.0f))) {
				id copy = ((id (*)(id, SEL))objc_msgSend)(anim, sel_registerName("copy"));
				if (copy != nil) {
					sweet_frr_t boost = { 80.0f, 120.0f, 120.0f };
					((void (*)(id, SEL, sweet_frr_t))objc_msgSend)(copy, s_set, boost);
					orig_add_anim(self, _cmd, copy, key);
					((void (*)(id, SEL))objc_msgSend)(copy, sel_registerName("release"));
					return;
				}
			}
		}
	}
	orig_add_anim(self, _cmd, anim, key);
}

__attribute__((constructor))
static void
sweet_120hz_init(void)
{
	int ok_scr = 0, ok_fps = 0, ok_rng = 0, ok_anim = 0;

	Class scr = objc_getClass("UIScreen");
	if (scr) {
		Method m = class_getInstanceMethod(scr, sel_registerName("maximumFramesPerSecond"));
		if (m) {
			orig_max_fps = (long (*)(id, SEL))method_getImplementation(m);
			method_setImplementation(m, (IMP)hook_max_fps);
			ok_scr = 1;
		}
	}

	Class dl = objc_getClass("CADisplayLink");
	if (dl) {
		Method m_fps = class_getInstanceMethod(dl, sel_registerName("setPreferredFramesPerSecond:"));
		if (m_fps) {
			orig_set_fps = (void (*)(id, SEL, long))method_getImplementation(m_fps);
			method_setImplementation(m_fps, (IMP)hook_set_fps);
			ok_fps = 1;
		}
		Method m_rng = class_getInstanceMethod(dl, sel_registerName("setPreferredFrameRateRange:"));
		if (m_rng && same_types(method_getTypeEncoding(m_rng), "v28@0:8{CAFrameRateRange=fff}16")) {
			orig_set_range = (void (*)(id, SEL, sweet_frr_t))method_getImplementation(m_rng);
			method_setImplementation(m_rng, (IMP)hook_set_range);
			ok_rng = 1;
		}
	}

	Class layer = objc_getClass("CALayer");
	if (layer) {
		Method m_add = class_getInstanceMethod(layer, sel_registerName("addAnimation:forKey:"));
		if (m_add) {
			orig_add_anim = (void (*)(id, SEL, id, id))method_getImplementation(m_add);
			method_setImplementation(m_add, (IMP)hook_add_anim);
			ok_anim = 1;
		}
	}

	fprintf(stderr, "sweet-120hz: active (UIScreen=%d DL_fps=%d DL_rng=%d CALayer=%d)\n",
	    ok_scr, ok_fps, ok_rng, ok_anim);
}
