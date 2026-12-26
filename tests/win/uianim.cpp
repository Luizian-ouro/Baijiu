// SPDX-License-Identifier: LGPL-2.1-or-later
/* Windows Animation Manager: transitions, storyboards, their schedule, and the timer.
 * This is C++ because it implements a lot of the interfaces itself. */
#include "wintest.h"
#include <math.h>
#include <string>
#include <initguid.h>
#include <uianimation.h>

/* missing in the headers of mingw-w64 */
#define E_SHUTDOWN              ((HRESULT)0x802A0002)
#define E_REENTRANCY            ((HRESULT)0x802A0003)
#define E_SEALED                ((HRESULT)0x802A0004)
#define E_NOT_SET               ((HRESULT)0x802A0005)
#define E_NOT_DETERMINED        ((HRESULT)0x802A0006)
#define E_BOOLEAN               ((HRESULT)0x802A0008)
#define E_OWNER                 ((HRESULT)0x802A0009)
#define E_AMBIGUOUS             ((HRESULT)0x802A000A)
#define E_ACTIVE                ((HRESULT)0x802A0101)
#define E_NOT_PLAYING           ((HRESULT)0x802A0102)
#define E_START_AFTER_END       ((HRESULT)0x802A0103)
#define E_END_NOT_DETERMINED    ((HRESULT)0x802A0104)
#define E_LOOPS                 ((HRESULT)0x802A0105)
#define E_ALREADY_USED          ((HRESULT)0x802A0106)
#define E_NOT_IN_STORYBOARD     ((HRESULT)0x802A0107)
#define E_ECLIPSED              ((HRESULT)0x802A0108)
#define E_TIME                  ((HRESULT)0x802A0109)
#define E_CONNECTED             ((HRESULT)0x802A010A)

#define START UI_ANIMATION_KEYFRAME_STORYBOARD_START
#define EVENTUALLY (-1)

static IUIAnimationTransitionLibrary *library;
static IUIAnimationTransitionFactory *factory;
static IUIAnimationManager *manager;

static std::string events;

static void expect_hr(int line, HRESULT hr, HRESULT expected)
{
	CHECK(hr == expected, "line %d: %#lx, expected %#lx", line, hr, expected);
}
#define HR(call, expected) expect_hr(__LINE__, call, expected)
#define OK(call) expect_hr(__LINE__, call, S_OK)

static void expect_double(int line, double value, double expected)
{
	CHECK(fabs(value - expected) < 1e-6, "line %d: %.9f, expected %.9f", line, value, expected);
}
#define EQ(value, expected) expect_double(__LINE__, value, expected)

static void expect_events(int line, const char *expected)
{
	CHECK(events == expected, "line %d: got \"%s\", expected \"%s\"", line, events.c_str(), expected);
	events.clear();
}
#define EVENTS(expected) expect_events(__LINE__, expected)

template <class T> static ULONG refs(T *object)
{
	object->AddRef();
	return object->Release();
}

template <class T> struct Object : T
{
	LONG count = 1;

	STDMETHODIMP QueryInterface(REFIID iid, void **obj) override
	{
		if (iid == IID_IUnknown || iid == __uuidof(T)) {
			AddRef();
			*obj = this;
			return S_OK;
		}
		*obj = NULL;
		return E_NOINTERFACE;
	}
	STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&count); }
	STDMETHODIMP_(ULONG) Release() override { return InterlockedDecrement(&count); }
};

static void log(const char *format, ...)
{
	char buffer[200];
	va_list args;

	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	if (!events.empty())
		events += ' ';
	events += buffer;
}

/* what the callbacks write about a storyboard is its tag */
static char name_of(IUIAnimationStoryboard *storyboard)
{
	UINT32 id;

	if (!storyboard)
		return '-';
	return storyboard->GetTag(NULL, &id) == S_OK ? (char)id : '?';
}

static const char *status_name(int status)
{
	static const char *names[] = { "building", "scheduled", "cancelled", "playing", "truncated", "finished",
				       "ready", "insufficient" };
	return status >= 0 && status < 8 ? names[status] : "?";
}

struct StoryboardEvents : Object<IUIAnimationStoryboardEventHandler>
{
	bool updates = false;
	void (*on_status)(IUIAnimationStoryboard *, int) = NULL;

	STDMETHODIMP OnStoryboardStatusChanged(IUIAnimationStoryboard *storyboard,
					       UI_ANIMATION_STORYBOARD_STATUS status,
					       UI_ANIMATION_STORYBOARD_STATUS) override
	{
		UI_ANIMATION_STORYBOARD_STATUS current;

		log("%c:%s", name_of(storyboard), status_name(status));
		OK(storyboard->GetStatus(&current));
		CHECK(current == status, "%d, %d", current, status);
		if (on_status)
			on_status(storyboard, status);
		return S_OK;
	}
	STDMETHODIMP OnStoryboardUpdated(IUIAnimationStoryboard *storyboard) override
	{
		if (updates)
			log("%c:updated", name_of(storyboard));
		return S_OK;
	}
};

struct VariableEvents : Object<IUIAnimationVariableChangeHandler>
{
	STDMETHODIMP OnValueChanged(IUIAnimationStoryboard *storyboard, IUIAnimationVariable *variable,
				    double value, double previous) override
	{
		double current;

		log("%c:%g->%g", name_of(storyboard), previous, value);
		OK(variable->GetValue(&current));
		EQ(current, value);
		OK(variable->GetPreviousValue(&current));
		EQ(current, previous);
		HR(variable->SetLowerBound(0), E_REENTRANCY);
		HR(manager->Pause(), E_REENTRANCY);
		HR(manager->Update(100, NULL), E_REENTRANCY);
		return S_OK;
	}
};

struct IntegerEvents : Object<IUIAnimationVariableIntegerChangeHandler>
{
	STDMETHODIMP OnIntegerValueChanged(IUIAnimationStoryboard *storyboard, IUIAnimationVariable *,
					   int value, int previous) override
	{
		log("%c:%d->%d", name_of(storyboard), previous, value);
		return S_OK;
	}
};

struct ManagerEvents : Object<IUIAnimationManagerEventHandler>
{
	STDMETHODIMP OnManagerStatusChanged(UI_ANIMATION_MANAGER_STATUS status,
					    UI_ANIMATION_MANAGER_STATUS previous) override
	{
		log("manager:%s", status == UI_ANIMATION_MANAGER_BUSY ? "busy" : "idle");
		CHECK(status != previous);
		return S_OK;
	}
};

struct Comparison : Object<IUIAnimationPriorityComparison>
{
	const char *name;
	HRESULT result;

	Comparison(const char *name, HRESULT result) : name(name), result(result) {}

	STDMETHODIMP HasPriority(IUIAnimationStoryboard *scheduled, IUIAnimationStoryboard *storyboard,
				 UI_ANIMATION_PRIORITY_EFFECT effect) override
	{
		log("%s(%c,%c,%s)", name, name_of(scheduled), name_of(storyboard),
		    effect == UI_ANIMATION_PRIORITY_EFFECT_FAILURE ? "failure" : "delay");
		HR(manager->Pause(), E_REENTRANCY);
		HR(scheduled->Abandon(), E_REENTRANCY);
		return result;
	}
};

static StoryboardEvents storyboard_events;
static VariableEvents variable_events;
static IntegerEvents integer_events;
static ManagerEvents manager_events;

static IUIAnimationTransition *linear(double duration, double value)
{
	IUIAnimationTransition *transition = NULL;

	OK(library->CreateLinearTransition(duration, value, &transition));
	return transition;
}

static IUIAnimationVariable *new_variable(double value)
{
	IUIAnimationVariable *variable = NULL;

	OK(manager->CreateAnimationVariable(value, &variable));
	return variable;
}

static IUIAnimationStoryboard *new_storyboard(char name)
{
	IUIAnimationStoryboard *storyboard = NULL;

	OK(manager->CreateStoryboard(&storyboard));
	OK(storyboard->SetTag(NULL, name));
	OK(storyboard->SetStoryboardEventHandler(&storyboard_events));
	return storyboard;
}

/* a storyboard with one transition */
static IUIAnimationStoryboard *animate(char name, IUIAnimationVariable *variable, IUIAnimationTransition *transition)
{
	IUIAnimationStoryboard *storyboard = new_storyboard(name);

	OK(storyboard->AddTransition(variable, transition));
	transition->Release();
	return storyboard;
}

static void schedule_at(int line, IUIAnimationStoryboard *storyboard, double time,
			UI_ANIMATION_SCHEDULING_RESULT expected)
{
	UI_ANIMATION_SCHEDULING_RESULT result = (UI_ANIMATION_SCHEDULING_RESULT)99;

	expect_hr(line, storyboard->Schedule(time, &result), S_OK);
	CHECK(result == expected, "line %d: %d, expected %d", line, result, expected);
}
#define SCHEDULE(storyboard, time) schedule_at(__LINE__, storyboard, time, UI_ANIMATION_SCHEDULING_SUCCEEDED)
#define SCHEDULE_FAILS(storyboard, time, result) schedule_at(__LINE__, storyboard, time, result)

static double get(IUIAnimationVariable *variable)
{
	double value = -1000;

	OK(variable->GetValue(&value));
	return value;
}

static double get_final(IUIAnimationVariable *variable)
{
	double value = -1000;

	OK(variable->GetFinalValue(&value));
	return value;
}

static double at(IUIAnimationVariable *variable, double time)
{
	OK(manager->Update(time, NULL));
	return get(variable);
}

static int storyboard_status(IUIAnimationStoryboard *storyboard)
{
	UI_ANIMATION_STORYBOARD_STATUS status = (UI_ANIMATION_STORYBOARD_STATUS)99;

	OK(storyboard->GetStatus(&status));
	return status;
}

static void new_manager(void)
{
	events.clear();
	storyboard_events.updates = false;
	storyboard_events.on_status = NULL;
	OK(CoCreateInstance(CLSID_UIAnimationManager, NULL, CLSCTX_INPROC_SERVER, IID_IUIAnimationManager,
			    (void **)&manager));
	OK(manager->SetAnimationMode(UI_ANIMATION_MODE_ENABLED));
}

static void release_manager(void)
{
	CHECK(manager->Release() == 0);
	manager = NULL;
}

/* plays one transition that starts with a value and a velocity at the time 0 */
struct Player
{
	IUIAnimationVariable *variable;
	IUIAnimationStoryboard *storyboard;

	Player(IUIAnimationTransition *transition, double value, double velocity = 0)
	{
		new_manager();
		variable = new_variable(value);
		if (velocity)
			OK(transition->SetInitialVelocity(velocity));
		storyboard = animate('A', variable, transition);
		SCHEDULE(storyboard, 0);
		events.clear();
	}
	~Player()
	{
		OK(manager->AbandonAllStoryboards());
		CHECK(storyboard->Release() == 0);
		CHECK(variable->Release() == 0);
		release_manager();
	}
	double operator()(double time) { return at(variable, time); }
	bool playing() { return storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_PLAYING; }
};

static void library_transitions(void)
{
	IUIAnimationTransition *t;
	double d;

	OK(library->CreateInstantaneousTransition(5, &t));
	{
		OK(t->IsDurationKnown());
		OK(t->GetDuration(&d));
		EQ(d, 0);
		Player p(t, 1);
		EQ(get_final(p.variable), 5);
		EQ(p(0), 5);
		CHECK(!p.playing());
	}

	OK(library->CreateConstantTransition(2, &t));
	{
		OK(t->GetDuration(&d));
		EQ(d, 2);
		Player p(t, 7);
		EQ(p(1), 7);
		CHECK(p.playing());
		EQ(p(2), 7);
		CHECK(!p.playing());
	}

	OK(library->CreateDiscreteTransition(1, 9, 2, &t));
	{
		OK(t->GetDuration(&d));
		EQ(d, 3);
		Player p(t, 4);
		EQ(p(0.9), 4);
		EQ(p(1.1), 9);
		EQ(p(2.9), 9);
		CHECK(p.playing());
		EQ(p(3), 9);
		CHECK(!p.playing());
	}

	{
		Player p(linear(4, 10), 2);
		EQ(p(0), 2);
		EQ(p(1), 4);
		EQ(p(2.5), 7);
		EQ(p(4), 10);
		CHECK(!p.playing());
		EQ(p(5), 10);
	}

	OK(library->CreateLinearTransitionFromSpeed(4, 10, &t));
	{
		d = 5;
		HR(t->IsDurationKnown(), S_FALSE);
		HR(t->GetDuration(&d), E_NOT_DETERMINED);
		Player p(t, 2);
		EQ(p(1), 6);
		CHECK(p.playing());
		EQ(p(2), 10);
		CHECK(!p.playing());
	}
	OK(library->CreateLinearTransitionFromSpeed(4, 10, &t));
	{
		OK(t->SetInitialValue(30));
		OK(t->IsDurationKnown());
		OK(t->GetDuration(&d));
		EQ(d, 5);
		Player p(t, 2);
		EQ(p(1), 26);
		EQ(p(5), 10);
	}

	/* amplitude = velocity * period / (2 * pi) */
	OK(library->CreateSinusoidalTransitionFromVelocity(3, 4, &t));
	{
		double amplitude = 6 * 4 / (2 * M_PI);
		Player p(t, 10, 6);
		EQ(p(0), 10);
		EQ(p(1), 10 + amplitude);
		EQ(p(1.5), 10 + amplitude * sqrt(0.5));
		EQ(p(2), 10);
		EQ(p(3), 10 - amplitude);
		CHECK(!p.playing());
	}

	OK(library->CreateSinusoidalTransitionFromRange(10, 2, 6, 4, UI_ANIMATION_SLOPE_INCREASING, &t));
	{
		Player p(t, 4);
		EQ(p(0), 4);
		EQ(p(1), 6);
		EQ(p(2), 4);
		EQ(p(3), 2);
		EQ(p(4), 4);
		EQ(p(10), 4);
		CHECK(!p.playing());
	}
	OK(library->CreateSinusoidalTransitionFromRange(10, 2, 6, 4, UI_ANIMATION_SLOPE_DECREASING, &t));
	{
		Player p(t, 4);
		EQ(p(1), 2);
		EQ(p(3), 6);
	}

	/* accelerates for 2 seconds, decelerates for 1 of 4: the highest speed is 10 / 2.5 */
	OK(library->CreateAccelerateDecelerateTransition(4, 10, 0.5, 0.25, &t));
	{
		Player p(t, 0);
		EQ(p(1), 1);
		EQ(p(2), 4);
		EQ(p(2.5), 6);
		EQ(p(3), 8);
		EQ(p(3.5), 9.5);
		EQ(p(4), 10);
		CHECK(!p.playing());
	}
	OK(library->CreateAccelerateDecelerateTransition(4, 10, 0, 0, &t));
	{
		Player p(t, 2);
		EQ(p(1), 4);
		EQ(p(3), 8);
	}
	/* with a start velocity it still arrives in time and stops there */
	OK(library->CreateAccelerateDecelerateTransition(4, 10, 0.5, 0.5, &t));
	{
		Player p(t, 0, 1);
		double previous = 0, value;

		EQ(p(1e-3) / 1e-3, 1.0005 + (p(1e-3) / 1e-3 - 1.0005));
		for (int i = 1; i <= 40; ++i) {
			value = p(i * 0.1);
			CHECK(value > previous, "%d: %f, %f", i, value, previous);
			previous = value;
		}
		EQ(previous, 10);
		CHECK(!p.playing());
	}

	/* value changes by velocity * duration / 4 until it turns back */
	OK(library->CreateReversalTransition(2, &t));
	{
		Player p(t, 5, 8);
		EQ(p(1), 9);
		EQ(p(0.5 + 1), 8);
		EQ(p(2), 5);
	}

	OK(library->CreateCubicTransition(2, 10, 0, &t));
	{
		Player p(t, 0);
		EQ(p(0.5), 10 * (3 * 0.0625 - 2 * 0.015625));
		EQ(p(1), 5);
		EQ(p(2), 10);
	}
	OK(library->CreateCubicTransition(2, 10, 5, &t));
	{
		Player p(t, 0, 5);
		EQ(p(0.5), 2.5);
		EQ(p(1.5), 7.5);
	}

	/* a parabola: with half of the velocity on average it takes 1 second */
	OK(library->CreateSmoothStopTransition(3, 10, &t));
	{
		Player p(t, 0, 20);
		EQ(p(0.5), 7.5);
		EQ(p(1), 10);
		CHECK(!p.playing());
	}
	/* too slow, takes the longest time */
	OK(library->CreateSmoothStopTransition(2, 10, &t));
	{
		Player p(t, 0);
		EQ(p(1), 5);
		CHECK(p.playing());
		EQ(p(2), 10);
		CHECK(!p.playing());
	}

	/* falls 5 with the acceleration 10 */
	OK(library->CreateParabolicTransitionFromAcceleration(0, -10, -10, &t));
	{
		HR(t->GetDuration(&d), E_NOT_DETERMINED);
		Player p(t, 5);
		EQ(p(0.5), 3.75);
		CHECK(p.playing());
		EQ(p(1), 0);
		CHECK(!p.playing());
	}
}

static void library_errors(void)
{
	IUIAnimationTransition *t;
	double d;

	HR(library->CreateLinearTransition(1, 1, NULL), E_POINTER);
	t = NULL;
	CHECK(FAILED(library->CreateLinearTransition(-1, 1, &t)));
	CHECK(FAILED(library->CreateLinearTransitionFromSpeed(0, 1, &t)));
	CHECK(FAILED(library->CreateSinusoidalTransitionFromVelocity(1, 0, &t)));
	CHECK(FAILED(library->CreateAccelerateDecelerateTransition(1, 1, 0.75, 0.5, &t)));
	CHECK(FAILED(library->CreateAccelerateDecelerateTransition(1, 1, -0.5, 0.5, &t)));

	t = linear(1, 2);
	HR(t->GetDuration(NULL), E_POINTER);
	OK(t->GetDuration(&d));
	CHECK(t->Release() == 0);
}

struct Ease : Object<IUIAnimationInterpolator>
{
	double value = 0, duration = 2, target = 8;
	UI_ANIMATION_DEPENDENCIES deps = UI_ANIMATION_DEPENDENCY_DURATION;

	STDMETHODIMP SetInitialValueAndVelocity(double v, double velocity) override
	{
		value = v;
		EQ(velocity, 0);
		return S_OK;
	}
	STDMETHODIMP SetDuration(double d) override { duration = d; return S_OK; }
	STDMETHODIMP GetDuration(double *d) override { *d = duration; return S_OK; }
	STDMETHODIMP GetFinalValue(double *v) override { *v = target; return S_OK; }
	STDMETHODIMP InterpolateValue(double offset, double *v) override
	{
		*v = value + (target - value) * offset * offset / (duration * duration);
		return S_OK;
	}
	STDMETHODIMP InterpolateVelocity(double offset, double *v) override
	{
		*v = (target - value) * 2 * offset / (duration * duration);
		return S_OK;
	}
	STDMETHODIMP GetDependencies(UI_ANIMATION_DEPENDENCIES *v, UI_ANIMATION_DEPENDENCIES *velocity,
				     UI_ANIMATION_DEPENDENCIES *d) override
	{
		*v = UI_ANIMATION_DEPENDENCY_INTERMEDIATE_VALUES;
		*velocity = UI_ANIMATION_DEPENDENCY_NONE;
		*d = (UI_ANIMATION_DEPENDENCIES)(UI_ANIMATION_DEPENDENCY_INTERMEDIATE_VALUES | deps);
		return S_OK;
	}
};

static void interpolators(void)
{
	IUIAnimationTransition *t;
	UI_ANIMATION_KEYFRAME key;
	Ease ease, second;
	double d;

	HR(factory->CreateTransition(NULL, &t), E_POINTER);
	HR(factory->CreateTransition(&ease, NULL), E_POINTER);

	OK(factory->CreateTransition(&ease, &t));
	CHECK(ease.count > 1);
	OK(t->IsDurationKnown());
	OK(t->GetDuration(&d));
	EQ(d, 2);
	{
		Player p(t, 4);
		EQ(p(1), 5);
		EQ(p(1.5), 4 + 4 * 2.25 / 4);
		EQ(p(2), 8);
		CHECK(!p.playing());
	}
	CHECK(ease.count == 1, "%ld", ease.count);

	/* gets a new duration between keyframes */
	OK(factory->CreateTransition(&second, &t));
	new_manager();
	{
		IUIAnimationVariable *variable = new_variable(0);
		IUIAnimationStoryboard *storyboard = new_storyboard('A');

		OK(storyboard->AddKeyframeAtOffset(START, 4, &key));
		OK(storyboard->AddTransitionBetweenKeyframes(variable, t, START, key));
		t->Release();
		SCHEDULE(storyboard, 0);
		EQ(second.duration, 4);
		EQ(at(variable, 2), 2);
		EQ(at(variable, 4), 8);
		storyboard->Release();
		variable->Release();
	}
	release_manager();
	CHECK(second.count == 1);
}

static void variables(void)
{
	IUIAnimationVariable *variable, *other, *found;
	IUIAnimationStoryboard *storyboard, *current;
	INT32 integer;
	UINT32 id;
	double value;
	IUnknown *object;

	new_manager();
	HR(manager->CreateAnimationVariable(1, NULL), E_POINTER);
	variable = new_variable(1.5);
	HR(variable->GetValue(NULL), E_POINTER);
	EQ(get(variable), 1.5);
	EQ(get_final(variable), 1.5);
	OK(variable->GetPreviousValue(&value));
	EQ(value, 1.5);
	OK(variable->GetCurrentStoryboard(&current));
	CHECK(!current);

	/* rounding */
	OK(variable->GetIntegerValue(&integer));
	CHECK(integer == 2, "%d", integer);
	OK(variable->SetRoundingMode(UI_ANIMATION_ROUNDING_FLOOR));
	OK(variable->GetIntegerValue(&integer));
	CHECK(integer == 1, "%d", integer);
	OK(variable->SetRoundingMode(UI_ANIMATION_ROUNDING_CEILING));
	OK(variable->GetFinalIntegerValue(&integer));
	CHECK(integer == 2, "%d", integer);
	CHECK(FAILED(variable->SetRoundingMode((UI_ANIMATION_ROUNDING_MODE)3)));

	/* tags */
	HR(variable->GetTag(&object, &id), E_NOT_SET);
	OK(variable->SetTag(library, 5));
	OK(variable->GetTag(&object, &id));
	CHECK(object == library && id == 5);
	object->Release();
	OK(variable->GetTag(NULL, NULL));
	other = new_variable(0);
	OK(manager->GetVariableFromTag(library, 5, &found));
	CHECK(found == variable);
	found->Release();
	OK(other->SetTag(library, 5));
	HR(manager->GetVariableFromTag(library, 5, &found), E_AMBIGUOUS);
	OK(other->SetTag(library, 6));
	OK(manager->GetVariableFromTag(library, 6, &found));
	CHECK(found == other);
	found->Release();
	found = other;
	manager->GetVariableFromTag(library, 7, &found);
	CHECK(!found);

	/* bounds only limit what one gets */
	OK(other->SetLowerBound(2));
	OK(other->SetUpperBound(6));
	EQ(get(other), 2);
	storyboard = animate('A', other, linear(10, 10));
	SCHEDULE(storyboard, 0);
	EQ(at(other, 1), 2);
	EQ(at(other, 3), 3);
	OK(other->GetCurrentStoryboard(&current));
	CHECK(current == storyboard);
	current->Release();
	EQ(at(other, 5), 5);
	EQ(at(other, 9), 6);
	EQ(get_final(other), 6);
	EQ(at(other, 10), 6);
	OK(other->GetCurrentStoryboard(&current));
	CHECK(!current);

	storyboard->Release();
	CHECK(other->Release() == 0);
	CHECK(variable->Release() == 0);
	release_manager();
}

static void event_order(void)
{
	IUIAnimationVariable *variable;
	IUIAnimationStoryboard *storyboard;
	UI_ANIMATION_UPDATE_RESULT result;
	UI_ANIMATION_MANAGER_STATUS status;
	double elapsed;

	new_manager();
	OK(manager->SetManagerEventHandler(&manager_events));
	variable = new_variable(0);
	OK(variable->SetVariableChangeHandler(&variable_events));
	OK(variable->SetVariableIntegerChangeHandler(&integer_events));
	storyboard = animate('A', variable, linear(4, 2));
	storyboard_events.updates = true;
	CHECK(storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_BUILDING);
	HR(storyboard->GetElapsedTime(&elapsed), E_NOT_PLAYING);

	OK(manager->Update(10, &result));
	CHECK(result == UI_ANIMATION_UPDATE_NO_CHANGE);
	EVENTS("");
	OK(manager->GetStatus(&status));
	CHECK(status == UI_ANIMATION_MANAGER_IDLE);

	SCHEDULE(storyboard, 10);
	EVENTS("A:scheduled A:playing manager:busy");
	OK(manager->GetStatus(&status));
	CHECK(status == UI_ANIMATION_MANAGER_BUSY);
	SCHEDULE_FAILS(storyboard, 10, UI_ANIMATION_SCHEDULING_ALREADY_SCHEDULED);
	HR(storyboard->SetTag(NULL, 1), E_ACTIVE);
	HR(storyboard->HoldVariable(variable), E_ACTIVE);

	OK(manager->Update(10, &result));
	CHECK(result == UI_ANIMATION_UPDATE_NO_CHANGE);
	EVENTS("");
	OK(manager->Update(10.5, &result));
	CHECK(result == UI_ANIMATION_UPDATE_VARIABLES_CHANGED);
	EVENTS("A:0->0.25 A:updated");
	OK(storyboard->GetElapsedTime(&elapsed));
	EQ(elapsed, 0.5);
	OK(manager->Update(11, &result));
	EVENTS("A:0.25->0.5 A:0->1 A:updated");
	HR(manager->Update(10.9, &result), E_TIME);
	HR(storyboard->Schedule(10.9, NULL), S_OK);	/* it's already scheduled */
	OK(manager->Update(14, &result));
	CHECK(result == UI_ANIMATION_UPDATE_VARIABLES_CHANGED);
	EVENTS("A:0.5->2 A:1->2 A:updated A:finished A:ready manager:idle");
	CHECK(storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_READY);
	HR(storyboard->HoldVariable(variable), E_SEALED);
	OK(storyboard->SetTag(NULL, 'A'));

	/* it can be played again, there's nothing to change */
	SCHEDULE(storyboard, 14);
	OK(manager->Update(16, &result));
	CHECK(result == UI_ANIMATION_UPDATE_NO_CHANGE);
	OK(storyboard->Abandon());
	EVENTS("A:scheduled A:playing manager:busy manager:idle");
	CHECK(storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_READY);

	CHECK(refs(&storyboard_events) > 1);
	storyboard->Release();
	variable->Release();
	release_manager();
	CHECK(refs(&storyboard_events) == 1);
	CHECK(refs(&manager_events) == 1 && refs(&variable_events) == 1 && refs(&integer_events) == 1);
}

static void keyframes(void)
{
	IUIAnimationVariable *x, *y;
	IUIAnimationStoryboard *storyboard;
	IUIAnimationTransition *first, *second, *t;
	UI_ANIMATION_KEYFRAME after, later, key;

	new_manager();
	x = new_variable(0);
	y = new_variable(100);
	storyboard = new_storyboard('A');

	first = linear(1, 10);
	second = linear(2, 30);
	OK(storyboard->AddTransition(x, first));
	HR(storyboard->AddTransition(x, first), E_ALREADY_USED);
	HR(first->SetInitialValue(1), E_SEALED);
	OK(storyboard->AddTransition(x, second));
	HR(storyboard->AddTransition(NULL, second), E_POINTER);
	HR(storyboard->AddTransition(x, NULL), E_POINTER);

	OK(storyboard->AddKeyframeAfterTransition(first, &after));
	OK(storyboard->AddKeyframeAtOffset(after, 0.5, &later));
	HR(storyboard->AddKeyframeAtOffset(START, 0, NULL), E_POINTER);
	t = linear(1, 0);
	HR(storyboard->AddKeyframeAfterTransition(t, &key), E_NOT_IN_STORYBOARD);

	/* y goes to 0 from 1 to 1.5 */
	HR(storyboard->AddTransitionBetweenKeyframes(y, t, later, after), E_START_AFTER_END);
	OK(storyboard->AddTransitionBetweenKeyframes(y, t, after, later));
	t->Release();
	t = linear(1, 50);
	HR(storyboard->AddTransitionAtKeyframe(y, t, START), E_ECLIPSED);
	OK(storyboard->AddTransitionAtKeyframe(y, t, later));
	t->Release();
	first->Release();
	second->Release();

	SCHEDULE(storyboard, 0);
	EQ(get_final(x), 30);
	EQ(get_final(y), 50);
	EQ(at(x, 0.5), 5);
	EQ(get(y), 100);
	EQ(at(x, 1), 10);
	EQ(at(x, 1.25), 12.5);
	EQ(get(y), 50);
	EQ(at(x, 1.5), 15);
	EQ(get(y), 0);
	EQ(at(x, 2), 20);
	EQ(get(y), 25);
	EQ(at(x, 2.75), 27.5);
	EQ(get(y), 50);
	CHECK(storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_PLAYING);
	EQ(at(x, 3), 30);
	CHECK(storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_READY);
	storyboard->Release();

	/* a transition that starts before the last one has ended cuts it */
	storyboard = new_storyboard('B');
	OK(storyboard->AddKeyframeAtOffset(START, 1, &key));
	t = linear(4, 0);
	OK(storyboard->AddTransitionAtKeyframe(y, t, START));
	t->Release();
	OK(library->CreateCubicTransition(1, 100, 0, &t));	/* goes on with the velocity */
	OK(storyboard->AddTransitionAtKeyframe(y, t, key));
	t->Release();
	SCHEDULE(storyboard, 3);
	EQ(at(y, 3.5), 43.75);
	EQ(at(y, 4), 37.5);
	EQ(at(y, 4.01), 37.5 - 0.125 + (3 * 62.5 + 2 * 12.5) * 0.0001 + (-12.5 - 2 * 62.5) * 0.000001);
	EQ(at(y, 5), 100);
	CHECK(storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_READY);
	storyboard->Release();

	/* other manager */
	{
		IUIAnimationManager *previous = manager;
		IUIAnimationVariable *foreign;

		new_manager();
		foreign = new_variable(0);
		OK(previous->CreateStoryboard(&storyboard));
		t = linear(1, 1);
		HR(storyboard->AddTransition(foreign, t), E_OWNER);
		t->Release();
		storyboard->Release();
		foreign->Release();
		release_manager();
		manager = previous;
	}

	x->Release();
	y->Release();
	release_manager();
}

static void loops(void)
{
	IUIAnimationVariable *x;
	IUIAnimationStoryboard *storyboard;
	IUIAnimationTransition *up, *down, *end, *t;
	UI_ANIMATION_KEYFRAME start, stop, key;
	double value;

	/* 1 second to 10, 3 times (1 second to 20, 1 second back to 10), 1 second to 0 */
	new_manager();
	x = new_variable(0);
	storyboard = new_storyboard('A');
	t = linear(1, 10);
	up = linear(1, 20);
	down = linear(1, 10);
	end = linear(1, 0);
	OK(storyboard->AddTransition(x, t));
	OK(storyboard->AddKeyframeAfterTransition(t, &start));
	OK(storyboard->AddTransition(x, up));
	OK(storyboard->AddTransition(x, down));
	OK(storyboard->AddKeyframeAfterTransition(down, &stop));
	OK(storyboard->AddTransition(x, end));
	HR(storyboard->RepeatBetweenKeyframes(stop, start, 2), E_START_AFTER_END);
	CHECK(FAILED(storyboard->RepeatBetweenKeyframes(start, stop, -5)));
	OK(storyboard->RepeatBetweenKeyframes(start, stop, 3));
	OK(storyboard->AddKeyframeAtOffset(start, 0.5, &key));
	HR(storyboard->RepeatBetweenKeyframes(key, stop, 3), E_LOOPS);
	t->Release();
	up->Release();
	down->Release();
	end->Release();

	SCHEDULE(storyboard, 0);
	EQ(get_final(x), 0);
	EQ(at(x, 0.5), 5);
	EQ(at(x, 1.5), 15);
	EQ(at(x, 2.5), 15);
	EQ(at(x, 3.25), 12.5);
	EQ(at(x, 4), 20);
	EQ(at(x, 4.75), 12.5);
	EQ(at(x, 6), 20);
	EQ(at(x, 6.5), 15);
	EQ(at(x, 7), 10);
	EQ(at(x, 7.5), 5);
	CHECK(storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_PLAYING);
	EQ(at(x, 8), 0);
	CHECK(storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_READY);
	storyboard->Release();

	/* an endless loop that is concluded finishes the iteration */
	storyboard = new_storyboard('B');
	up = linear(1, 20);
	down = linear(1, 0);
	end = linear(1, 50);
	OK(storyboard->AddTransition(x, up));
	OK(storyboard->AddTransition(x, down));
	OK(storyboard->AddKeyframeAfterTransition(down, &stop));
	OK(storyboard->AddTransition(x, end));
	OK(storyboard->RepeatBetweenKeyframes(START, stop, UI_ANIMATION_REPEAT_INDEFINITELY));
	up->Release();
	down->Release();
	end->Release();
	SCHEDULE(storyboard, 10);
	HR(x->GetFinalValue(&value), E_NOT_DETERMINED);
	EQ(at(x, 110.5), 10);
	EQ(at(x, 201), 20);
	OK(storyboard->Conclude());
	EQ(get_final(x), 50);
	EQ(at(x, 201.5), 10);
	EQ(at(x, 202), 0);
	EQ(at(x, 202.5), 25);
	EQ(at(x, 203), 50);
	CHECK(storyboard_status(storyboard) == UI_ANIMATION_STORYBOARD_READY);
	storyboard->Release();

	/* the length depends on a transition that starts later */
	storyboard = new_storyboard('C');
	OK(library->CreateLinearTransitionFromSpeed(10, 0, &t));
	OK(storyboard->AddTransition(x, t));
	OK(storyboard->AddKeyframeAfterTransition(t, &key));
	OK(storyboard->RepeatBetweenKeyframes(START, key, 2));
	t->Release();
	storyboard->Release();
	storyboard = new_storyboard('D');
	OK(library->CreateLinearTransitionFromSpeed(10, 0, &t));
	OK(storyboard->AddTransition(x, t));
	OK(storyboard->AddKeyframeAfterTransition(t, &key));
	t->Release();
	OK(library->CreateLinearTransitionFromSpeed(10, 50, &t));
	OK(storyboard->AddTransition(x, t));
	OK(storyboard->AddKeyframeAtOffset(START, 0.5, &start));
	OK(storyboard->AddKeyframeAfterTransition(t, &stop));
	HR(storyboard->RepeatBetweenKeyframes(start, stop, 2), E_START_AFTER_END);
	HR(storyboard->RepeatBetweenKeyframes(START, stop, 2), E_END_NOT_DETERMINED);
	t->Release();
	storyboard->Release();

	x->Release();
	release_manager();
}

static void held_variables(void)
{
	IUIAnimationVariable *x, *y;
	IUIAnimationStoryboard *a, *b;
	IUIAnimationTransition *t;

	/* A animates x for 1 second and holds it as long as y is animated */
	new_manager();
	x = new_variable(0);
	y = new_variable(0);
	a = animate('A', x, linear(1, 10));
	t = linear(4, 40);
	OK(a->AddTransition(y, t));
	t->Release();
	OK(a->HoldVariable(x));
	SCHEDULE(a, 0);
	events.clear();

	b = animate('B', x, linear(1, 0));
	OK(b->SetLongestAcceptableDelay(EVENTUALLY));
	SCHEDULE(b, 0);
	EVENTS("B:scheduled");
	EQ(at(x, 2), 10);
	EQ(at(x, 3.5), 10);
	EVENTS("");
	EQ(at(x, 4.5), 5);
	EVENTS("B:playing A:finished A:ready");
	EQ(at(x, 5), 0);
	b->Release();
	a->Release();

	/* without that it can start after 1 second */
	a = animate('A', x, linear(1, 10));
	t = linear(4, 0);
	OK(a->AddTransition(y, t));
	t->Release();
	SCHEDULE(a, 10);
	b = animate('B', x, linear(1, 0));
	OK(b->SetLongestAcceptableDelay(1));
	SCHEDULE(b, 10);
	EQ(at(x, 11), 10);
	EQ(at(x, 11.5), 5);
	EQ(get(y), 40 - 15);
	EQ(at(x, 12), 0);
	EQ(at(y, 13), 10);
	a->Release();
	b->Release();
	x->Release();
	y->Release();
	release_manager();
}

/* what happens to storyboards that animate the same variable */
static void conflicts(void)
{
	IUIAnimationVariable *x, *y;
	IUIAnimationStoryboard *a, *b, *c;
	IUIAnimationTransition *t;
	UI_ANIMATION_KEYFRAME key;

	/* without comparisons the old one is cut where it is */
	new_manager();
	x = new_variable(0);
	y = new_variable(0);
	a = animate('A', x, linear(10, 100));
	SCHEDULE(a, 0);
	EQ(at(x, 5), 50);
	events.clear();
	b = animate('B', x, linear(1, 0));
	SCHEDULE(b, 5);
	EVENTS("B:scheduled A:truncated A:ready B:playing");
	EQ(at(x, 5.5), 25);
	EQ(at(x, 6), 0);
	EVENTS("B:finished B:ready");

	/* it goes on if there's something left to do */
	a->Release();
	a = animate('A', x, linear(10, 100));
	t = linear(10, 100);
	OK(a->AddTransition(y, t));
	t->Release();
	SCHEDULE(a, 10);
	OK(manager->Update(15, NULL));
	events.clear();
	SCHEDULE(b, 15);
	EVENTS("B:scheduled B:playing");
	EQ(at(x, 15.5), 25);
	EQ(get(y), 55);
	EQ(at(x, 16), 0);
	EQ(at(x, 18), 0);
	EQ(at(y, 20), 100);
	EQ(get(x), 0);
	EVENTS("B:finished B:ready A:finished A:ready");
	a->Release();
	b->Release();

	/* the velocity is taken over */
	a = animate('A', x, linear(10, 100));
	SCHEDULE(a, 20);
	OK(manager->Update(22, NULL));
	OK(library->CreateReversalTransition(2, &t));
	b = animate('B', x, t);
	SCHEDULE(b, 22);
	EQ(at(x, 23), 25);
	EQ(at(x, 24), 20);
	events.clear();
	a->Release();
	b->Release();

	{
		Comparison cancel("cancel", S_FALSE), trim("trim", S_FALSE), conclude("conclude", S_FALSE),
			compress("compress", S_FALSE);

		OK(manager->SetCancelPriorityComparison(&cancel));
		OK(manager->SetTrimPriorityComparison(&trim));
		OK(manager->SetConcludePriorityComparison(&conclude));
		OK(manager->SetCompressPriorityComparison(&compress));

		/* nothing is allowed */
		a = animate('A', x, linear(10, 100));
		SCHEDULE(a, 30);
		OK(manager->Update(31, NULL));
		events.clear();
		b = animate('B', x, linear(1, 0));
		SCHEDULE_FAILS(b, 31, UI_ANIMATION_SCHEDULING_INSUFFICIENT_PRIORITY);
		EVENTS("trim(A,B,failure) compress(A,B,failure) B:insufficient B:ready");
		EQ(at(x, 32), 36);

		/* there's enough time to wait */
		OK(b->SetLongestAcceptableDelay(10));
		SCHEDULE(b, 32);
		EVENTS("trim(A,B,delay) B:scheduled");
		CHECK(storyboard_status(b) == UI_ANIMATION_STORYBOARD_SCHEDULED);
		EQ(get_final(x), 0);
		EQ(at(x, 38), 84);

		/* another one behind that */
		c = animate('C', x, linear(1, 50));
		OK(c->SetLongestAcceptableDelay(1));
		SCHEDULE_FAILS(c, 38, UI_ANIMATION_SCHEDULING_INSUFFICIENT_PRIORITY);
		EVENTS("cancel(B,C,failure) trim(B,C,failure) compress(A,C,failure) C:insufficient C:ready");
		cancel.result = S_OK;
		SCHEDULE_FAILS(c, 38, UI_ANIMATION_SCHEDULING_INSUFFICIENT_PRIORITY);
		EVENTS("cancel(B,C,failure) trim(A,C,failure) compress(A,C,failure) C:insufficient C:ready");
		CHECK(storyboard_status(b) == UI_ANIMATION_STORYBOARD_SCHEDULED);
		OK(c->SetLongestAcceptableDelay(2));
		SCHEDULE(c, 38);
		EVENTS("cancel(B,C,failure) trim(A,C,delay) C:scheduled B:cancelled B:ready");
		CHECK(storyboard_status(b) == UI_ANIMATION_STORYBOARD_READY);
		EQ(at(x, 40), 100);
		EVENTS("C:playing A:finished A:ready");
		EQ(at(x, 41), 50);
		EVENTS("C:finished C:ready");
		c->Release();

		/* played 4 times as fast to be ready in 2 seconds */
		cancel.result = S_FALSE;
		compress.result = S_OK;
		a->Release();
		a = animate('A', x, linear(10, 100));
		SCHEDULE(a, 50);
		OK(manager->Update(52, NULL));
		EQ(get(x), 60);
		events.clear();
		OK(b->SetLongestAcceptableDelay(2));
		SCHEDULE(b, 52);
		EVENTS("trim(A,B,failure) compress(A,B,failure) B:scheduled");
		EQ(at(x, 53), 80);
		EQ(at(x, 54), 100);
		EQ(at(x, 54.5), 50);
		EQ(at(x, 55), 0);
		EVENTS("B:playing A:finished A:ready B:finished B:ready");

		/* no time at all */
		SCHEDULE(a, 60);
		OK(manager->Update(61, NULL));
		events.clear();
		OK(b->SetLongestAcceptableDelay(0));
		SCHEDULE(b, 61);
		EVENTS("trim(A,B,failure) compress(A,B,failure) B:scheduled B:playing");
		EQ(at(x, 61.5), 50);
		EVENTS("A:finished A:ready");
		EQ(at(x, 62), 0);

		/* an endless loop has to be concluded first */
		a->Release();
		a = new_storyboard('A');
		t = linear(1, 100);
		OK(a->AddTransition(x, t));
		t->Release();
		t = linear(1, 0);
		OK(a->AddTransition(x, t));
		OK(a->AddKeyframeAfterTransition(t, &key));
		OK(a->RepeatBetweenKeyframes(START, key, UI_ANIMATION_REPEAT_INDEFINITELY));
		t->Release();
		SCHEDULE(a, 70);
		EQ(at(x, 75.5), 50);
		events.clear();
		OK(b->SetLongestAcceptableDelay(EVENTUALLY));
		SCHEDULE_FAILS(b, 75.5, UI_ANIMATION_SCHEDULING_INSUFFICIENT_PRIORITY);
		EVENTS("trim(A,B,failure) conclude(A,B,failure) trim(A,B,failure) B:insufficient B:ready");
		conclude.result = S_OK;
		SCHEDULE(b, 75.5);
		EVENTS("trim(A,B,failure) conclude(A,B,failure) trim(A,B,delay) B:scheduled");
		EQ(at(x, 75.75), 25);
		EQ(at(x, 76), 0);
		EQ(at(x, 77), 0);
		events.clear();

		/* results */
		SCHEDULE(a, 80);
		trim.result = E_FAIL;
		HR(b->Schedule(80, NULL), E_FAIL);
		trim.result = S_OK + 5;
		HR(b->Schedule(80, NULL), E_BOOLEAN);
		OK(a->Abandon());

		OK(manager->SetCancelPriorityComparison(NULL));
		CHECK(refs(&cancel) == 1);
		a->Release();
		b->Release();
		x->Release();
		y->Release();
		release_manager();
		CHECK(refs(&trim) == 1 && refs(&conclude) == 1 && refs(&compress) == 1);
	}
}

static void finish_and_pause(void)
{
	IUIAnimationVariable *x, *y;
	IUIAnimationStoryboard *a, *b;
	UI_ANIMATION_MANAGER_STATUS status;
	UI_ANIMATION_UPDATE_RESULT result;

	new_manager();
	x = new_variable(0);
	y = new_variable(0);
	a = animate('A', x, linear(10, 100));
	b = animate('B', y, linear(10, 100));
	SCHEDULE(a, 0);
	SCHEDULE(b, 0);
	EQ(at(x, 5), 50);
	OK(a->Finish(1));
	EQ(at(x, 5.5), 75);
	EQ(get(y), 55);
	EQ(at(x, 6), 100);
	CHECK(storyboard_status(a) == UI_ANIMATION_STORYBOARD_READY);
	OK(manager->FinishAllStoryboards(0));
	EQ(at(y, 6), 100);
	CHECK(storyboard_status(b) == UI_ANIMATION_STORYBOARD_READY);
	a->Release();
	b->Release();

	/* the time doesn't go on while the manager is paused */
	a = animate('A', x, linear(10, 0));
	SCHEDULE(a, 10);
	EQ(at(x, 12), 80);
	OK(manager->Pause());
	OK(manager->GetStatus(&status));
	CHECK(status == UI_ANIMATION_MANAGER_IDLE);
	OK(manager->Update(15, &result));
	CHECK(result == UI_ANIMATION_UPDATE_NO_CHANGE);
	EQ(get(x), 80);
	OK(manager->Resume());
	OK(manager->GetStatus(&status));
	CHECK(status == UI_ANIMATION_MANAGER_BUSY);
	EQ(at(x, 100), 80);
	EQ(at(x, 101), 70);
	OK(manager->AbandonAllStoryboards());
	EQ(at(x, 102), 70);
	OK(manager->GetStatus(&status));
	CHECK(status == UI_ANIMATION_MANAGER_IDLE);

	/* no animations */
	OK(manager->SetAnimationMode(UI_ANIMATION_MODE_DISABLED));
	SCHEDULE(a, 110);
	EQ(at(x, 110), 0);
	CHECK(storyboard_status(a) == UI_ANIMATION_STORYBOARD_READY);
	OK(manager->SetAnimationMode(UI_ANIMATION_MODE_ENABLED));
	a->Release();

	/* in one call */
	{
		IUIAnimationTransition *t = linear(2, 10);

		OK(manager->ScheduleTransition(x, t, 120));
		CHECK(t->Release() > 0);
		EQ(at(x, 121), 5);
		EQ(at(x, 122), 10);
	}

	a = animate('A', x, linear(10, 100));
	SCHEDULE(a, 130);
	EQ(at(x, 131), 19);
	OK(manager->Shutdown());
	HR(manager->Update(132, NULL), E_SHUTDOWN);
	HR(x->SetUpperBound(1), E_SHUTDOWN);
	HR(a->Schedule(132, NULL), E_SHUTDOWN);
	CHECK(refs(&storyboard_events) == 1);
	CHECK(a->Release() == 0);

	/* objects can outlive the manager */
	x->Release();
	release_manager();
	CHECK(y->Release() == 0);
}

static IUIAnimationStoryboard *next_storyboard;

/* a storyboard that starts another one when it is ready */
static void schedule_next(IUIAnimationStoryboard *storyboard, int status)
{
	if (name_of(storyboard) == 'A' && status == UI_ANIMATION_STORYBOARD_FINISHED) {
		SCHEDULE_FAILS(next_storyboard, 1, UI_ANIMATION_SCHEDULING_DEFERRED);
		HR(manager->Pause(), E_REENTRANCY);
	}
}

static void deferred_schedule(void)
{
	IUIAnimationVariable *x;
	IUIAnimationStoryboard *a;

	new_manager();
	OK(manager->SetManagerEventHandler(&manager_events));
	x = new_variable(0);
	a = animate('A', x, linear(1, 10));
	next_storyboard = animate('B', x, linear(1, 0));
	storyboard_events.on_status = schedule_next;
	SCHEDULE(a, 0);
	events.clear();
	EQ(at(x, 1), 10);
	EVENTS("A:finished A:ready B:scheduled B:playing");
	EQ(at(x, 1.5), 5);
	EQ(at(x, 2), 0);
	EVENTS("B:finished B:ready manager:idle");
	a->Release();
	next_storyboard->Release();
	x->Release();
	release_manager();
}

struct TimerEvents : Object<IUIAnimationTimerEventHandler>
{
	int pre = 0, post = 0;

	STDMETHODIMP OnPreUpdate() override { ++pre; return S_OK; }
	STDMETHODIMP OnPostUpdate() override { ++post; return S_OK; }
	STDMETHODIMP OnRenderingTooSlow(UINT32) override { return S_OK; }
};

static void run_messages(IUIAnimationTimer *timer, double limit, bool until_disabled)
{
	double end = seconds() + limit;
	MSG msg;

	while (seconds() < end && !(until_disabled && timer->IsEnabled() == S_FALSE)) {
		MsgWaitForMultipleObjects(0, NULL, FALSE, 10, QS_ALLINPUT);
		while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE))
			DispatchMessageW(&msg);
	}
}

static void timer(void)
{
	IUIAnimationTimer *timer, *second;
	IUIAnimationTimerUpdateHandler *handler;
	IUIAnimationVariable *x;
	IUIAnimationStoryboard *a;
	TimerEvents timer_events;
	double time, start;
	int pre, post;

	OK(CoCreateInstance(CLSID_UIAnimationTimer, NULL, CLSCTX_INPROC_SERVER, IID_IUIAnimationTimer,
			    (void **)&timer));
	HR(timer->IsEnabled(), S_FALSE);
	OK(timer->Enable());
	HR(timer->Enable(), S_FALSE);
	OK(timer->IsEnabled());
	OK(timer->Disable());
	HR(timer->Disable(), S_FALSE);
	HR(timer->GetTime(NULL), E_POINTER);
	OK(timer->GetTime(&start));
	Sleep(50);
	OK(timer->GetTime(&time));
	CHECK(time - start > 0.04 && time - start < 5, "%f", time - start);
	CHECK(fabs(time - seconds()) < 1, "%f, %f", time, seconds());

	/* the timer runs as long as there's something to do */
	new_manager();
	OK(manager->QueryInterface(IID_IUIAnimationTimerUpdateHandler, (void **)&handler));
	OK(timer->SetTimerUpdateHandler(handler, UI_ANIMATION_IDLE_BEHAVIOR_DISABLE));
	OK(timer->SetTimerEventHandler(&timer_events));
	HR(timer->IsEnabled(), S_FALSE);
	OK(CoCreateInstance(CLSID_UIAnimationTimer, NULL, CLSCTX_INPROC_SERVER, IID_IUIAnimationTimer,
			    (void **)&second));
	HR(second->SetTimerUpdateHandler(handler, UI_ANIMATION_IDLE_BEHAVIOR_DISABLE), E_CONNECTED);
	CHECK(second->Release() == 0);

	x = new_variable(0);
	a = animate('A', x, linear(0.5, 10));
	OK(timer->GetTime(&time));
	SCHEDULE(a, time);
	OK(timer->IsEnabled());
	run_messages(timer, 0.2, false);
	CHECK(get(x) > 0, "%f", get(x));
	run_messages(timer, 30, true);
	HR(timer->IsEnabled(), S_FALSE);
	EQ(get(x), 10);
	CHECK(timer_events.pre >= timer_events.post && timer_events.post >= 3, "%d, %d", timer_events.pre,
	      timer_events.post);

	/* or all the time */
	OK(timer->SetTimerUpdateHandler(NULL, UI_ANIMATION_IDLE_BEHAVIOR_CONTINUE));
	OK(timer->SetTimerUpdateHandler(handler, UI_ANIMATION_IDLE_BEHAVIOR_CONTINUE));
	pre = timer_events.pre;
	post = timer_events.post;
	OK(timer->Enable());
	run_messages(timer, 0.3, false);
	OK(timer->IsEnabled());
	CHECK(timer_events.pre > pre + 2, "%d", timer_events.pre - pre);
	CHECK(timer_events.post == post);

	a->Release();
	x->Release();
	CHECK(timer->Release() == 0);
	CHECK(refs(&timer_events) == 1);
	handler->Release();
	release_manager();
}

int main(void)
{
	OK(CoInitialize(NULL));
	OK(CoCreateInstance(CLSID_UIAnimationTransitionLibrary, NULL, CLSCTX_INPROC_SERVER,
			    IID_IUIAnimationTransitionLibrary, (void **)&library));
	OK(CoCreateInstance(CLSID_UIAnimationTransitionFactory, NULL, CLSCTX_INPROC_SERVER,
			    IID_IUIAnimationTransitionFactory, (void **)&factory));
	if (!library || !factory)
		return finish("uianim");

	RUN(library_transitions);
	RUN(library_errors);
	RUN(interpolators);
	RUN(variables);
	RUN(event_order);
	RUN(keyframes);
	RUN(loops);
	RUN(held_variables);
	RUN(conflicts);
	RUN(finish_and_pause);
	RUN(deferred_schedule);
	RUN(timer);

	CHECK(factory->Release() == 0);
	CHECK(library->Release() == 0);
	CoUninitialize();
	return finish("uianim");
}
