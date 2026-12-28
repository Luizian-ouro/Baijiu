// SPDX-License-Identifier: LGPL-2.1-or-later
/* A notification service (org.freedesktop.Notifications) for toast.c.  It does with a notification what the title
 * asks for: "click", "button <key>", "reply <text>", "expire", "dismiss" or "echo".  The last one sends back as a reply
 * what the service got. */
#include <dbus/dbus.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NAME "org.freedesktop.Notifications"
#define PATH "/org/freedesktop/Notifications"

static DBusConnection *bus;

static void emit(const char *name, dbus_uint32_t id, int type, const void *value)
{
	DBusMessage *msg = dbus_message_new_signal(PATH, NAME, name);

	dbus_message_append_args(msg, DBUS_TYPE_UINT32, &id, type, value, DBUS_TYPE_INVALID);
	dbus_connection_send(bus, msg, NULL);
	dbus_message_unref(msg);
}

static void emit_closed(dbus_uint32_t id, dbus_uint32_t reason)
{
	emit("NotificationClosed", id, DBUS_TYPE_UINT32, &reason);
}

static void append(char *buf, size_t size, const char *format, ...)
{
	size_t len = strlen(buf);
	va_list args;

	va_start(args, format);
	vsnprintf(buf + len, size - len, format, args);
	va_end(args);
}

static void describe_hints(DBusMessageIter *hints, char *buf, size_t size)
{
	for (; dbus_message_iter_get_arg_type(hints) == DBUS_TYPE_DICT_ENTRY; dbus_message_iter_next(hints)) {
		DBusMessageIter entry, variant, image;
		const char *key;

		dbus_message_iter_recurse(hints, &entry);
		dbus_message_iter_get_basic(&entry, &key);
		dbus_message_iter_next(&entry);
		dbus_message_iter_recurse(&entry, &variant);
		append(buf, size, "|%s=", key);
		switch (dbus_message_iter_get_arg_type(&variant)) {
		case DBUS_TYPE_STRING: {
			const char *str;

			dbus_message_iter_get_basic(&variant, &str);
			append(buf, size, "%s", str);
			break;
		}
		case DBUS_TYPE_STRUCT: {
			dbus_int32_t width, height;

			dbus_message_iter_recurse(&variant, &image);
			dbus_message_iter_get_basic(&image, &width);
			dbus_message_iter_next(&image);
			dbus_message_iter_get_basic(&image, &height);
			append(buf, size, "%dx%d", width, height);
			break;
		}
		default: {
			DBusBasicValue value = {0};

			dbus_message_iter_get_basic(&variant, &value);
			append(buf, size, "%d", dbus_message_iter_get_arg_type(&variant) == DBUS_TYPE_BYTE ? value.byt : value.i32);
			break;
		}
		}
	}
}

static dbus_uint32_t notify(DBusMessageIter *args)
{
	static dbus_uint32_t next_id = 1;
	const char *app, *icon, *title, *text, *str;
	dbus_uint32_t replaces, id;
	DBusMessageIter array;
	dbus_int32_t timeout;
	char buf[2000] = "";

	dbus_message_iter_get_basic(args, &app);
	dbus_message_iter_next(args);
	dbus_message_iter_get_basic(args, &replaces);
	dbus_message_iter_next(args);
	dbus_message_iter_get_basic(args, &icon);
	dbus_message_iter_next(args);
	dbus_message_iter_get_basic(args, &title);
	dbus_message_iter_next(args);
	dbus_message_iter_get_basic(args, &text);
	dbus_message_iter_next(args);
	append(buf, sizeof(buf), "%s|%s|%s|actions", app, replaces ? "replaces" : "new", text);
	dbus_message_iter_recurse(args, &array);
	for (; dbus_message_iter_get_arg_type(&array) == DBUS_TYPE_STRING; dbus_message_iter_next(&array)) {
		dbus_message_iter_get_basic(&array, &str);
		append(buf, sizeof(buf), ",%s", str);
	}
	dbus_message_iter_next(args);
	dbus_message_iter_recurse(args, &array);
	describe_hints(&array, buf, sizeof(buf));
	dbus_message_iter_next(args);
	dbus_message_iter_get_basic(args, &timeout);
	append(buf, sizeof(buf), "|timeout=%d", timeout);
	printf("%s: %s\n", title, buf);
	fflush(stdout);

	id = replaces ? replaces : next_id++;
	if (!strcmp(title, "click")) {
		str = "default";
		emit("ActionInvoked", id, DBUS_TYPE_STRING, &str);
		emit_closed(id, 2);
	} else if (!strncmp(title, "button ", 7)) {
		str = title + 7;
		emit("ActionInvoked", id, DBUS_TYPE_STRING, &str);
		emit_closed(id, 2);
	} else if (!strncmp(title, "reply ", 6)) {
		str = title + 6;
		emit("NotificationReplied", id, DBUS_TYPE_STRING, &str);
		emit_closed(id, 2);
	} else if (!strcmp(title, "echo")) {
		str = buf;
		emit("NotificationReplied", id, DBUS_TYPE_STRING, &str);
	} else if (!strcmp(title, "expire")) {
		emit_closed(id, 1);
	} else if (!strcmp(title, "dismiss")) {
		emit_closed(id, 2);
	}
	return id;
}

int main(void)
{
	static const char *caps[] = { "actions", "body", "body-markup", "icon-static", "inline-reply" }, **list = caps;
	DBusError error;

	dbus_error_init(&error);
	bus = dbus_bus_get(DBUS_BUS_SESSION, &error);
	if (!bus || dbus_bus_request_name(bus, NAME, DBUS_NAME_FLAG_DO_NOT_QUEUE, &error) != DBUS_REQUEST_NAME_REPLY_PRIMARY_OWNER) {
		fprintf(stderr, "notifyd: %s\n", error.message ? error.message : "there is a service already");
		return 1;
	}
	printf("ready\n");
	fflush(stdout);
	while (dbus_connection_read_write(bus, -1)) {
		DBusMessage *msg, *reply;
		DBusMessageIter args;

		while ((msg = dbus_connection_pop_message(bus))) {
			if (dbus_message_get_type(msg) != DBUS_MESSAGE_TYPE_METHOD_CALL) {
				dbus_message_unref(msg);
				continue;
			}
			reply = dbus_message_new_method_return(msg);
			dbus_message_iter_init(msg, &args);
			if (dbus_message_is_method_call(msg, NAME, "GetCapabilities")) {
				dbus_message_append_args(reply, DBUS_TYPE_ARRAY, DBUS_TYPE_STRING, &list, 5, DBUS_TYPE_INVALID);
				dbus_connection_send(bus, reply, NULL);
			} else if (dbus_message_is_method_call(msg, NAME, "Notify")) {
				/* a fast user: the signals come before the answer */
				dbus_uint32_t id = notify(&args);

				dbus_message_append_args(reply, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
				dbus_connection_send(bus, reply, NULL);
			} else if (dbus_message_is_method_call(msg, NAME, "CloseNotification")) {
				dbus_uint32_t id;

				dbus_message_iter_get_basic(&args, &id);
				dbus_connection_send(bus, reply, NULL);
				emit_closed(id, 3);
			}
			dbus_connection_flush(bus);
			dbus_message_unref(reply);
			dbus_message_unref(msg);
		}
	}
	return 0;
}
