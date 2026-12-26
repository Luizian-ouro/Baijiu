// SPDX-License-Identifier: LGPL-2.1-or-later
/* Interaction contexts of ninput.dll: gestures are recognised in packets of pointers that the test makes up. */
#include "wintest.h"
#include <math.h>
#include "interactioncontext.h"

#define FUNCS \
	X(CreateInteractionContext) \
	X(DestroyInteractionContext) \
	X(BufferPointerPacketsInteractionContext) \
	X(ProcessBufferedPacketsInteractionContext) \
	X(ProcessPointerFramesInteractionContext) \
	X(ProcessInertiaInteractionContext) \
	X(StopInteractionContext) \
	X(GetStateInteractionContext) \
	X(RegisterOutputCallbackInteractionContext) \
	X(GetInteractionConfigurationInteractionContext) \
	X(SetInteractionConfigurationInteractionContext) \
	X(GetPropertyInteractionContext) \
	X(SetPropertyInteractionContext) \
	X(GetMouseWheelParameterInteractionContext) \
	X(SetMouseWheelParameterInteractionContext) \
	X(SetInertiaParameterInteractionContext)

#define X(name) static typeof(name) *p##name;
FUNCS
#undef X

static HINTERACTIONCONTEXT context;
static INTERACTION_CONTEXT_OUTPUT outputs[64];
static unsigned int count;
static LARGE_INTEGER now, frequency;
static UINT32 frame = 100;

static void CALLBACK output(void *data, const INTERACTION_CONTEXT_OUTPUT *output)
{
	CHECK(data == &context, "%p", data);
	if (count < ARRAYSIZE(outputs))
		outputs[count++] = *output;
}

/* one packet, some milliseconds after the one before */
static void packet(POINTER_INPUT_TYPE type, UINT32 id, DWORD flags, int x, int y, unsigned int elapsed, int wheel)
{
	POINTER_INFO info;
	HRESULT hr;

	now.QuadPart += frequency.QuadPart * elapsed / 1000;
	memset(&info, 0, sizeof(info));
	info.pointerType = type;
	info.pointerId = id;
	info.frameId = ++frame;
	info.pointerFlags = flags | POINTER_FLAG_INRANGE | POINTER_FLAG_PRIMARY;
	info.ptPixelLocation.x = info.ptPixelLocationRaw.x = x;
	info.ptPixelLocation.y = info.ptPixelLocationRaw.y = y;
	info.ptHimetricLocation.x = info.ptHimetricLocationRaw.x = x * 2540 / 96;
	info.ptHimetricLocation.y = info.ptHimetricLocationRaw.y = y * 2540 / 96;
	info.PerformanceCount = now.QuadPart;
	info.historyCount = 1;
	info.InputData = wheel;
	if (flags & POINTER_FLAG_DOWN)
		info.ButtonChangeType = flags & POINTER_FLAG_SECONDBUTTON ? POINTER_CHANGE_SECONDBUTTON_DOWN
									  : POINTER_CHANGE_FIRSTBUTTON_DOWN;
	hr = pProcessPointerFramesInteractionContext(context, 1, 1, &info);
	CHECK(hr == S_OK, "%#lx", hr);
}

#define MOUSE_DOWN (POINTER_FLAG_DOWN | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON)
#define MOUSE_MOVE (POINTER_FLAG_UPDATE | POINTER_FLAG_INCONTACT | POINTER_FLAG_FIRSTBUTTON)
#define MOUSE_UP   POINTER_FLAG_UP
#define RIGHT_DOWN (POINTER_FLAG_DOWN | POINTER_FLAG_INCONTACT | POINTER_FLAG_SECONDBUTTON)
#define TOUCH_DOWN (POINTER_FLAG_DOWN | POINTER_FLAG_INCONTACT)
#define TOUCH_MOVE (POINTER_FLAG_UPDATE | POINTER_FLAG_INCONTACT)

static void configure(INTERACTION_ID id, UINT32 flags)
{
	INTERACTION_CONTEXT_CONFIGURATION config = { id, flags }, got = { id };
	HRESULT hr;

	hr = pSetInteractionConfigurationInteractionContext(context, 1, &config);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = pGetInteractionConfigurationInteractionContext(context, 1, &got);
	CHECK(hr == S_OK && got.enable == flags, "%#lx, %#x", hr, got.enable);
}

static void start(void)
{
	HRESULT hr = pCreateInteractionContext(&context);

	CHECK(hr == S_OK, "%#lx", hr);
	hr = pSetPropertyInteractionContext(context, INTERACTION_CONTEXT_PROPERTY_FILTER_POINTERS, FALSE);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = pRegisterOutputCallbackInteractionContext(context, output, &context);
	CHECK(hr == S_OK, "%#lx", hr);
	count = 0;
	QueryPerformanceCounter(&now);
}

static void stop(void)
{
	HRESULT hr = pDestroyInteractionContext(context);

	CHECK(hr == S_OK, "%#lx", hr);
}

static BOOL near_to(float a, float b)
{
	return fabsf(a - b) < 0.01f;
}

static void test_properties(void)
{
	UINT32 value;
	float param;
	HRESULT hr;

	hr = pCreateInteractionContext(&context);
	CHECK(hr == S_OK, "%#lx", hr);
	/* the recognisers of the Windows App SDK depend on this and don't set it */
	value = 5;
	hr = pGetPropertyInteractionContext(context, INTERACTION_CONTEXT_PROPERTY_MEASUREMENT_UNITS, &value);
	CHECK(hr == S_OK && value == 1, "%#lx, %u", hr, value);
	hr = pSetPropertyInteractionContext(context, INTERACTION_CONTEXT_PROPERTY_MEASUREMENT_UNITS, 0);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = pSetPropertyInteractionContext(context, INTERACTION_CONTEXT_PROPERTY_MEASUREMENT_UNITS, 7);
	CHECK(hr == E_INVALIDARG, "%#lx", hr);
	hr = pGetPropertyInteractionContext(context, INTERACTION_CONTEXT_PROPERTY_MEASUREMENT_UNITS, &value);
	CHECK(hr == S_OK && value == 0, "%#lx, %u", hr, value);
	hr = pSetMouseWheelParameterInteractionContext(context, MOUSE_WHEEL_PARAMETER_CHAR_TRANSLATION_Y, 20);
	CHECK(hr == S_OK, "%#lx", hr);
	hr = pGetMouseWheelParameterInteractionContext(context, MOUSE_WHEEL_PARAMETER_CHAR_TRANSLATION_Y, &param);
	CHECK(hr == S_OK && param == 20, "%#lx, %f", hr, param);
	stop();
	hr = pCreateInteractionContext(NULL);
	CHECK(hr == E_POINTER, "%#lx", hr);
}

static void test_tap(void)
{
	INTERACTION_STATE state = INTERACTION_STATE_MAX;
	HRESULT hr;

	start();
	configure(INTERACTION_ID_TAP, INTERACTION_CONFIGURATION_FLAG_TAP | INTERACTION_CONFIGURATION_FLAG_TAP_DOUBLE);
	configure(INTERACTION_ID_SECONDARY_TAP, INTERACTION_CONFIGURATION_FLAG_SECONDARY_TAP);

	packet(PT_MOUSE, 1, MOUSE_DOWN, 100, 200, 10, 0);
	CHECK(!count, "%u outputs", count);
	hr = pGetStateInteractionContext(context, NULL, &state);
	CHECK(hr == S_OK && state == INTERACTION_STATE_IN_INTERACTION, "%#lx, %u", hr, state);
	packet(PT_MOUSE, 1, MOUSE_UP, 101, 200, 50, 0);
	CHECK(count == 1, "%u outputs", count);
	CHECK(outputs[0].interactionId == INTERACTION_ID_TAP && outputs[0].arguments.tap.count == 1, "%u, %u",
	      outputs[0].interactionId, outputs[0].arguments.tap.count);
	CHECK(outputs[0].inputType == PT_MOUSE, "%u", (UINT)outputs[0].inputType);
	CHECK(fabsf(outputs[0].x - 100) <= 1 && outputs[0].y == 200, "%f, %f", outputs[0].x, outputs[0].y);

	/* the second one in time */
	packet(PT_MOUSE, 1, MOUSE_DOWN, 101, 200, 100, 0);
	packet(PT_MOUSE, 1, MOUSE_UP, 101, 200, 50, 0);
	CHECK(count == 2 && outputs[1].interactionId == INTERACTION_ID_TAP && outputs[1].arguments.tap.count == 2,
	      "%u outputs", count);

	/* the right button */
	count = 0;
	packet(PT_MOUSE, 1, RIGHT_DOWN, 300, 200, 3000, 0);
	packet(PT_MOUSE, 1, MOUSE_UP, 300, 200, 50, 0);
	CHECK(count == 1 && outputs[0].interactionId == INTERACTION_ID_SECONDARY_TAP, "%u outputs, %u", count,
	      outputs[0].interactionId);
	CHECK(outputs[0].x == 300 && outputs[0].y == 200, "%f, %f", outputs[0].x, outputs[0].y);

	/* moved too far */
	count = 0;
	packet(PT_MOUSE, 1, MOUSE_DOWN, 100, 200, 3000, 0);
	packet(PT_MOUSE, 1, MOUSE_MOVE, 180, 200, 50, 0);
	packet(PT_MOUSE, 1, MOUSE_UP, 100, 200, 50, 0);
	CHECK(!count, "%u outputs", count);
	stop();
}

static void test_manipulation(void)
{
	const INTERACTION_ARGUMENTS_MANIPULATION *args;
	float x = 0, y = 0;
	unsigned int i;
	HRESULT hr;

	start();
	configure(INTERACTION_ID_MANIPULATION, INTERACTION_CONFIGURATION_FLAG_MANIPULATION
		  | INTERACTION_CONFIGURATION_FLAG_MANIPULATION_TRANSLATION_X
		  | INTERACTION_CONFIGURATION_FLAG_MANIPULATION_TRANSLATION_Y
		  | INTERACTION_CONFIGURATION_FLAG_MANIPULATION_SCALING
		  | INTERACTION_CONFIGURATION_FLAG_MANIPULATION_TRANSLATION_INERTIA);
	now.QuadPart -= frequency.QuadPart / 5;	/* the inertia follows the real time */

	packet(PT_TOUCH, 2, TOUCH_DOWN, 100, 100, 10, 0);
	packet(PT_TOUCH, 2, TOUCH_MOVE, 101, 100, 10, 0);
	CHECK(!count, "%u outputs", count);
	for (i = 1; i <= 10; i++)
		packet(PT_TOUCH, 2, TOUCH_MOVE, 100 + 20 * i, 100, 10, 0);
	CHECK(count >= 9, "%u outputs", count);
	CHECK(outputs[0].interactionId == INTERACTION_ID_MANIPULATION, "%u", outputs[0].interactionId);
	CHECK(outputs[0].interactionFlags == INTERACTION_FLAG_BEGIN, "%#x", outputs[0].interactionFlags);
	for (i = 0; i < count; i++) {
		args = &outputs[i].arguments.manipulation;
		x += args->delta.translationX;
		y += args->delta.translationY;
		CHECK(near_to(args->cumulative.translationX, x) && near_to(args->cumulative.translationY, y),
		      "%u: %f, %f", i, args->cumulative.translationX, args->cumulative.translationY);
		CHECK(args->delta.scale == 1 && args->cumulative.scale == 1, "%u: %f", i, args->delta.scale);
		CHECK(i == 0 || outputs[i].interactionFlags == INTERACTION_FLAG_NONE, "%u: %#x", i,
		      outputs[i].interactionFlags);
	}
	CHECK(x > 170 && x <= 200 && !y, "%f, %f", x, y);
	args = &outputs[count - 1].arguments.manipulation;
	CHECK(args->velocity.velocityX > 1 && args->velocity.velocityX < 3 && !args->velocity.velocityY, "%f, %f",
	      args->velocity.velocityX, args->velocity.velocityY);	/* pixels in a millisecond */

	/* it goes on by itself */
	count = 0;
	hr = pSetInertiaParameterInteractionContext(context, INERTIA_PARAMETER_TRANSLATION_DECELERATION, 0.01f);
	CHECK(hr == S_OK, "%#lx", hr);
	packet(PT_TOUCH, 2, POINTER_FLAG_UP, 300, 100, 1, 0);
	CHECK(count && !(outputs[count - 1].interactionFlags & INTERACTION_FLAG_END), "%u outputs, %#x", count,
	      count ? outputs[count - 1].interactionFlags : 0);
	for (i = 0; i < 100 && !(count && outputs[count - 1].interactionFlags & INTERACTION_FLAG_END); i++) {
		Sleep(10);
		if (count == ARRAYSIZE(outputs))
			count = 1;
		hr = pProcessInertiaInteractionContext(context);
		CHECK(hr == S_OK, "%#lx", hr);
	}
	CHECK(count && outputs[count - 1].interactionFlags == (INTERACTION_FLAG_END | INTERACTION_FLAG_INERTIA),
	      "%u outputs, %#x", count, count ? outputs[count - 1].interactionFlags : 0);
	args = &outputs[count - 1].arguments.manipulation;
	CHECK(args->cumulative.translationX > x + 20 && !args->cumulative.translationY, "%f, %f",
	      args->cumulative.translationX, args->cumulative.translationY);
	stop();
}

static void test_wheel(void)
{
	unsigned int i;
	float y = 0;

	start();
	configure(INTERACTION_ID_MANIPULATION, INTERACTION_CONFIGURATION_FLAG_MANIPULATION
		  | INTERACTION_CONFIGURATION_FLAG_MANIPULATION_TRANSLATION_Y);
	packet(PT_MOUSE, 1, POINTER_FLAG_WHEEL, 100, 100, 10, 120);
	CHECK(count, "no output");
	for (i = 0; i < count; i++) {
		CHECK(outputs[i].interactionId == INTERACTION_ID_MANIPULATION, "%u", outputs[i].interactionId);
		y += outputs[i].arguments.manipulation.delta.translationY;
		CHECK(!outputs[i].arguments.manipulation.delta.translationX, "%f",
		      outputs[i].arguments.manipulation.delta.translationX);
	}
	CHECK(y > 0, "%f", y);
	stop();
}

int main(void)
{
	HMODULE module = LoadLibraryA("ninput.dll");

#define X(name) \
	p##name = (void *)GetProcAddress(module, #name); \
	CHECK(p##name != NULL, "missing");
	FUNCS
#undef X
	if (failures)
		return finish("gesture");
	QueryPerformanceFrequency(&frequency);

	RUN(test_properties);
	RUN(test_tap);
	RUN(test_manipulation);
	RUN(test_wheel);
	return finish("gesture");
}
