/* SPDX-License-Identifier: LGPL-2.1-or-later */
/* Checks of kernel functions, which testddi.sys makes itself, and ddi.c prints. */
#ifndef TESTDDI_H
#define TESTDDI_H

#define TESTDDI_NAME "lswtestddi"
#define IOCTL_TEST_NAME CTL_CODE(FILE_DEVICE_UNKNOWN, 0x940, METHOD_BUFFERED, FILE_ANY_ACCESS)	/* ULONG -> char[] */
#define IOCTL_TEST_RUN CTL_CODE(FILE_DEVICE_UNKNOWN, 0x941, METHOD_BUFFERED, FILE_ANY_ACCESS)	/* ULONG -> result */

struct result {
	LONG checks, failures;
	ULONG length;
	char text[8000];
};

#ifdef _NTDDK_

struct test {
	const char *name;
	void (*func)(void);
};

/* each file has one of these, which ends with an empty entry */
extern const struct test disk_tests[], io_tests[], lib_tests[], nmr_tests[], rtl_tests[];

/* the devices that tests create have an extension that starts with this */
struct test_device {
	NTSTATUS (*dispatch)(DEVICE_OBJECT *device, IRP *irp);
};
extern DRIVER_OBJECT *test_driver;

extern LONG checks;

void report(const char *file, int line, const char *cond, const char *format, ...)
	__attribute__((format(printf, 4, 5)));
#define CHECK(cond, ...) do { \
	InterlockedIncrement(&checks); \
	if (!(cond)) \
		report(__FILE__, __LINE__, #cond, "" __VA_ARGS__); \
} while (0)

/* threads of the system; wait_thread() is false if it isn't done after that many milliseconds */
void *start_thread(void (*func)(void *arg), void *arg);
int wait_thread(void *thread, ULONG ms);
void sleep_ms(ULONG ms);

#endif

#endif
