// SPDX-License-Identifier: LGPL-2.1-or-later
/* The Network Module Registrar, and sockets through it; part of testddi.sys. */
#define INITGUID
#include <ntifs.h>
#include <ntddk.h>
#include <winsock2.h>	/* of wskcompat */
#include <ws2ipdef.h>
#include "netioddk.h"
#include "wsk.h"
#include "testddi.h"

DEFINE_GUID(TEST_NPI, 0x3f0d8a11, 0x52a7, 0x4a3e, 0x8b, 0x51, 0x70, 0x1d, 0x2e, 0x90, 0x4c, 0x01);
DEFINE_GUID(OTHER_NPI, 0x3f0d8a11, 0x52a7, 0x4a3e, 0x8b, 0x51, 0x70, 0x1d, 0x2e, 0x90, 0x4c, 0x02);
DEFINE_GUID(WSK_NPI, 0x2227e803, 0x8d8b, 0x11d4, 0xab, 0xad, 0x00, 0x90, 0x27, 0x71, 0x9e, 0x09);

static NPI_MODULEID client_id = { sizeof(NPI_MODULEID), MIT_GUID, { { 0x3f0d8a11, 0x52a7, 0x4a3e, { 1 } } } };
static NPI_MODULEID provider_id = { sizeof(NPI_MODULEID), MIT_GUID, { { 0x3f0d8a11, 0x52a7, 0x4a3e, { 2 } } } };

/* what happens to a module, in letters: a = asked to attach, d = detach, c = clean up; capitals are the provider's */
static char log[64];
static LONG log_length;

static void add_log(char c)
{
	LONG pos = InterlockedIncrement(&log_length) - 1;

	if (pos < (LONG)sizeof(log) - 1)
		log[pos] = c;
}

static void clear_log(void)
{
	RtlZeroMemory(log, sizeof(log));
	log_length = 0;
}

#define CHECK_LOG(expected) do { \
	CHECK(!strcmp(log, expected), "%s", log); \
	clear_log(); \
} while (0)

/* a client or a provider; for the tests a binding is the only one of a module */
struct module {
	NPI_CLIENT_CHARACTERISTICS client;
	NPI_PROVIDER_CHARACTERISTICS provider;
	HANDLE handle;
	LONG attached, detached, cleaned;	/* times */
	NTSTATUS refuse;			/* the answer to a new binding, without attaching */
	NTSTATUS fail;				/* the answer after attaching */
	NTSTATUS detach_status;
	BOOLEAN complete_early;			/* before STATUS_PENDING is returned */
	ULONG delay;				/* of attaching */
	/* of the last binding */
	HANDLE binding;
	NTSTATUS attach_status;
	const NPI_REGISTRATION_INSTANCE *instance;
	void *peer;
	const void *dispatch;
	LONG calls;				/* through the dispatch tables */
};

struct dispatch {
	void (NTAPI *call)(struct module *module);
};

static void NTAPI module_call(struct module *module)
{
	InterlockedIncrement(&module->calls);
}

static const struct dispatch client_dispatch = { module_call }, provider_dispatch = { module_call };

static NTSTATUS NTAPI client_attach(HANDLE binding, void *context, NPI_REGISTRATION_INSTANCE *instance)
{
	struct module *module = context;

	add_log('a');
	CHECK(KeGetCurrentIrql() == PASSIVE_LEVEL);
	module->binding = binding;
	module->instance = instance;
	if (module->delay)
		sleep_ms(module->delay);
	if (module->refuse)
		return module->refuse;
	module->peer = (void *)0xdead;
	module->dispatch = (void *)0xdead;
	module->attach_status = NmrClientAttachProvider(binding, module, &client_dispatch, &module->peer,
							&module->dispatch);
	if (module->attach_status)
		return module->attach_status;
	InterlockedIncrement(&module->attached);
	return module->fail;
}

static NTSTATUS NTAPI client_detach(void *context)
{
	struct module *module = context;

	add_log('d');
	InterlockedIncrement(&module->detached);
	if (module->complete_early)
		NmrClientDetachProviderComplete(module->binding);
	return module->detach_status;
}

static void NTAPI client_cleanup(void *context)
{
	struct module *module = context;

	add_log('c');
	InterlockedIncrement(&module->cleaned);
}

static NTSTATUS NTAPI provider_attach(HANDLE binding, void *context, NPI_REGISTRATION_INSTANCE *instance,
				      void *client_context, const void *dispatch, void **provider_context,
				      const void **ret_dispatch)
{
	struct module *module = context;

	add_log('A');
	module->binding = binding;
	module->instance = instance;
	module->peer = client_context;
	module->dispatch = dispatch;
	if (module->delay)
		sleep_ms(module->delay);
	if (module->refuse)
		return module->refuse;
	*provider_context = module;
	*ret_dispatch = &provider_dispatch;
	InterlockedIncrement(&module->attached);
	return STATUS_SUCCESS;
}

static NTSTATUS NTAPI provider_detach(void *context)
{
	struct module *module = context;

	add_log('D');
	InterlockedIncrement(&module->detached);
	if (module->complete_early)
		NmrProviderDetachClientComplete(module->binding);
	return module->detach_status;
}

static void NTAPI provider_cleanup(void *context)
{
	struct module *module = context;

	add_log('C');
	InterlockedIncrement(&module->cleaned);
}

static void init_module(struct module *module)
{
	static const int specific[2] = { 1, 2 };
	NPI_CLIENT_CHARACTERISTICS client = {
		0, sizeof(client), client_attach, client_detach, client_cleanup,
		{ 0, sizeof(NPI_REGISTRATION_INSTANCE), &TEST_NPI, &client_id, 3, &specific[0] }
	};
	NPI_PROVIDER_CHARACTERISTICS provider = {
		0, sizeof(provider), provider_attach, provider_detach, provider_cleanup,
		{ 0, sizeof(NPI_REGISTRATION_INSTANCE), &TEST_NPI, &provider_id, 4, &specific[1] }
	};

	RtlZeroMemory(module, sizeof(*module));
	module->client = client;
	module->provider = provider;
}

static void add_client(struct module *module)
{
	NTSTATUS status = NmrRegisterClient(&module->client, module, &module->handle);

	CHECK(!status, "status %lx", status);
}

static void add_provider(struct module *module)
{
	NTSTATUS status = NmrRegisterProvider(&module->provider, module, &module->handle);

	CHECK(!status, "status %lx", status);
}

static void remove_client(struct module *module)
{
	NTSTATUS status = NmrDeregisterClient(module->handle);

	CHECK(status == STATUS_PENDING, "status %lx", status);
	status = NmrWaitForClientDeregisterComplete(module->handle);
	CHECK(!status, "status %lx", status);
}

static void remove_provider(struct module *module)
{
	NTSTATUS status = NmrDeregisterProvider(module->handle);

	CHECK(status == STATUS_PENDING, "status %lx", status);
	status = NmrWaitForProviderDeregisterComplete(module->handle);
	CHECK(!status, "status %lx", status);
}

static void test_nmr_binding(void)
{
	struct module client, provider, other;
	const struct dispatch *dispatch;

	clear_log();
	init_module(&client);
	init_module(&provider);
	init_module(&other);

	/* nobody has the same interface */
	other.provider.ProviderRegistrationInstance.NpiId = &OTHER_NPI;
	add_provider(&other);
	add_client(&client);
	CHECK_LOG("");
	add_provider(&provider);
	CHECK_LOG("aA");

	/* what they get to know of each other */
	CHECK(client.instance == &provider.provider.ProviderRegistrationInstance);
	CHECK(provider.instance == &client.client.ClientRegistrationInstance);
	CHECK(client.binding && client.binding == provider.binding);
	CHECK(client.peer == &provider && client.dispatch == &provider_dispatch);
	CHECK(provider.peer == &client && provider.dispatch == &client_dispatch);
	CHECK(client.handle && provider.handle && client.handle != provider.handle);
	dispatch = client.dispatch;
	dispatch->call(client.peer);
	dispatch = provider.dispatch;
	dispatch->call(provider.peer);
	CHECK(client.calls == 1 && provider.calls == 1);

	/* the one that goes is asked first */
	remove_provider(&provider);
	CHECK_LOG("DdcC");
	add_provider(&provider);
	CHECK_LOG("aA");
	remove_client(&client);
	CHECK_LOG("dDcC");
	add_client(&client);
	CHECK_LOG("aA");
	remove_client(&client);
	CHECK_LOG("dDcC");
	remove_provider(&provider);
	remove_provider(&other);
	CHECK_LOG("");
	CHECK(client.attached == 3 && client.detached == 3 && client.cleaned == 3);
	CHECK(provider.attached == 3 && provider.detached == 3 && provider.cleaned == 3);
	CHECK(!other.attached);

	/* functions that aren't needed */
	init_module(&client);
	init_module(&provider);
	client.client.ClientCleanupBindingContext = NULL;
	provider.provider.ProviderCleanupBindingContext = NULL;
	add_client(&client);
	add_provider(&provider);
	remove_client(&client);
	remove_provider(&provider);
	CHECK_LOG("aAdD");
}

static void test_nmr_many(void)
{
	struct module clients[3], providers[3];
	int i;

	clear_log();
	for (i = 0; i < 3; i++) {
		init_module(&clients[i]);
		init_module(&providers[i]);
	}
	for (i = 0; i < 3; i++)
		add_client(&clients[i]);
	for (i = 0; i < 3; i++) {
		add_provider(&providers[i]);
		CHECK_LOG("aAaAaA");
	}
	for (i = 0; i < 3; i++)
		CHECK(clients[i].attached == 3 && providers[i].attached == 3);
	remove_client(&clients[1]);
	CHECK_LOG("dDcCdDcCdDcC");
	CHECK(clients[1].cleaned == 3 && providers[0].cleaned == 1 && providers[2].cleaned == 1);
	CHECK(!clients[0].detached && !clients[2].detached);
	remove_provider(&providers[0]);
	CHECK_LOG("DdcCDdcC");
	add_client(&clients[1]);
	CHECK_LOG("aAaA");
	for (i = 0; i < 3; i++)
		remove_client(&clients[i]);
	remove_provider(&providers[2]);
	remove_provider(&providers[1]);
	for (i = 0; i < 3; i++) {
		CHECK(clients[i].attached == clients[i].detached && clients[i].attached == clients[i].cleaned);
		CHECK(providers[i].attached == providers[i].detached && providers[i].attached == providers[i].cleaned);
	}
}

static void test_nmr_refusal(void)
{
	struct module client, provider;

	clear_log();
	init_module(&client);
	init_module(&provider);

	/* the client doesn't want this provider */
	client.refuse = STATUS_NOINTERFACE;
	add_client(&client);
	add_provider(&provider);
	CHECK_LOG("a");
	remove_client(&client);
	CHECK_LOG("");

	/* the provider doesn't want this client, which gets the answer */
	client.refuse = 0;
	provider.refuse = STATUS_NOINTERFACE;
	add_client(&client);
	CHECK_LOG("aA");
	CHECK(client.attach_status == STATUS_NOINTERFACE, "status %lx", client.attach_status);
	remove_client(&client);
	provider.refuse = STATUS_NOT_SUPPORTED;
	add_client(&client);
	CHECK_LOG("aA");
	CHECK(client.attach_status == STATUS_NOT_SUPPORTED, "status %lx", client.attach_status);
	remove_client(&client);
	CHECK_LOG("");
	CHECK(!client.attached && !provider.attached);

	/* a client that fails after all has no binding, but the provider has had one */
	provider.refuse = 0;
	client.fail = STATUS_NO_MEMORY;
	add_client(&client);
	CHECK_LOG("aADC");
	client.fail = 0;
	remove_client(&client);
	remove_provider(&provider);
	CHECK_LOG("");
}

static void wait_client(void *arg)
{
	struct module *module = arg;
	NTSTATUS status = NmrWaitForClientDeregisterComplete(module->handle);

	CHECK(!status, "status %lx", status);
	add_log('w');
}

static void test_nmr_pending(void)
{
	struct module client, provider, next;
	NTSTATUS status;
	HANDLE binding;
	void *thread;

	clear_log();
	init_module(&client);
	init_module(&provider);
	add_client(&client);
	add_provider(&provider);
	CHECK_LOG("aA");

	/* both need time */
	client.detach_status = provider.detach_status = STATUS_PENDING;
	status = NmrDeregisterClient(client.handle);
	CHECK(status == STATUS_PENDING, "status %lx", status);
	CHECK_LOG("dD");
	thread = start_thread(wait_client, &client);
	sleep_ms(50);
	NmrProviderDetachClientComplete(provider.binding);
	sleep_ms(50);
	CHECK_LOG("");
	NmrClientDetachProviderComplete(client.binding);
	CHECK(wait_thread(thread, 10000));
	CHECK_LOG("cCw");

	/* the client only; it stays registered, and gets the next provider in the meantime */
	provider.detach_status = STATUS_SUCCESS;
	add_client(&client);
	CHECK_LOG("aA");
	binding = client.binding;
	status = NmrDeregisterProvider(provider.handle);
	CHECK(status == STATUS_PENDING, "status %lx", status);
	CHECK_LOG("Dd");
	init_module(&next);
	add_provider(&next);
	CHECK_LOG("aA");
	CHECK(client.binding != binding);
	NmrClientDetachProviderComplete(binding);
	CHECK_LOG("cC");
	status = NmrWaitForProviderDeregisterComplete(provider.handle);
	CHECK(!status, "status %lx", status);

	/* done before the function has returned STATUS_PENDING */
	client.complete_early = next.complete_early = TRUE;
	next.detach_status = STATUS_PENDING;
	remove_provider(&next);
	CHECK_LOG("DdcC");
	remove_client(&client);
	CHECK_LOG("");
}

static void test_nmr_errors(void)
{
	struct module client, provider;
	NTSTATUS status;
	HANDLE handle;

	clear_log();
	init_module(&client);
	init_module(&provider);
	add_client(&client);
	add_provider(&provider);

	/* not deregistered */
	status = NmrWaitForClientDeregisterComplete(client.handle);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	status = NmrWaitForProviderDeregisterComplete(provider.handle);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	/* of the other kind, or nothing at all */
	status = NmrDeregisterClient(provider.handle);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	status = NmrDeregisterProvider(client.handle);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	status = NmrWaitForClientDeregisterComplete(provider.handle);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	status = NmrWaitForClientDeregisterComplete(NULL);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	status = NmrDeregisterProvider((HANDLE)0x1234);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	CHECK_LOG("aA");
	remove_client(&client);
	/* it's gone */
	status = NmrWaitForClientDeregisterComplete(client.handle);
	CHECK(status == STATUS_INVALID_PARAMETER, "status %lx", status);
	status = NmrDeregisterClient(client.handle);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	remove_provider(&provider);

	status = NmrRegisterClient(NULL, NULL, &handle);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
	client.client.ClientAttachProvider = NULL;
	status = NmrRegisterClient(&client.client, NULL, &handle);
	CHECK(!NT_SUCCESS(status), "status %lx", status);
}

static void add_client_thread(void *arg)
{
	add_client(arg);
}

/* waits until another thread has done that much */
static void wait_log(const char *expected)
{
	int i;

	for (i = 0; i < 1000 && strcmp(log, expected); i++)
		sleep_ms(10);
	CHECK_LOG(expected);
}

/* one side goes while the other one is about to attach */
static void test_nmr_attaching(void)
{
	struct module client, provider;
	NTSTATUS status;
	void *thread;

	clear_log();
	init_module(&client);
	init_module(&provider);
	add_provider(&provider);
	client.delay = 1000;
	thread = start_thread(add_client_thread, &client);
	wait_log("a");
	status = NmrDeregisterProvider(provider.handle);
	CHECK(status == STATUS_PENDING, "status %lx", status);
	CHECK_LOG("");
	status = NmrWaitForProviderDeregisterComplete(provider.handle);
	CHECK(!status, "status %lx", status);
	CHECK(wait_thread(thread, 10000));
	/* whether they attach before they detach isn't said anywhere */
	CHECK(provider.attached == provider.detached && provider.attached == provider.cleaned);
	CHECK(client.attached == client.detached && client.attached == client.cleaned);
	clear_log();

	add_provider(&provider);
	CHECK(client.attached == client.detached + 1);
	remove_client(&client);
	clear_log();
	provider.delay = 1000;
	client.delay = 0;
	thread = start_thread(add_client_thread, &client);
	wait_log("aA");
	remove_client(&client);
	CHECK(wait_thread(thread, 10000));
	remove_provider(&provider);
	CHECK(provider.attached == provider.detached && provider.attached == provider.cleaned);
	CHECK(client.attached == client.detached && client.attached == client.cleaned);
}

#define ROUNDS 300

static void client_rounds(void *arg)
{
	struct module *module = arg;
	int i;

	for (i = 0; i < ROUNDS; i++) {
		add_client(module);
		if (i % 3 == 0)
			sleep_ms(1);
		remove_client(module);
	}
}

static void provider_rounds(void *arg)
{
	struct module *module = arg;
	int i;

	for (i = 0; i < ROUNDS; i++) {
		add_provider(module);
		if (i % 4 == 0)
			sleep_ms(1);
		remove_provider(module);
	}
}

static void test_nmr_threads(void)
{
	static struct module modules[6];	/* a thread that doesn't end may still use them */
	void *threads[6];
	int i, done = 0;

	for (i = 0; i < 6; i++)
		init_module(&modules[i]);
	for (i = 0; i < 6; i++)
		threads[i] = start_thread(i % 2 ? provider_rounds : client_rounds, &modules[i]);
	for (i = 0; i < 6; i++)
		done += wait_thread(threads[i], 60000);
	CHECK(done == 6, "%d threads are done", done);
	for (i = 0; i < 6; i++) {
		CHECK(modules[i].attached > 0);
		CHECK(modules[i].attached == modules[i].detached && modules[i].attached == modules[i].cleaned,
		      "%d: %ld %ld %ld", i, modules[i].attached, modules[i].detached, modules[i].cleaned);
	}
	clear_log();
}

/*
 * sockets
 */

struct wsk_client {
	NPI_CLIENT_CHARACTERISTICS client;
	HANDLE handle, binding;
	WSK_CLIENT_DISPATCH dispatch;
	WSK_PROVIDER_CHARACTERISTICS versions;
	WSK_PROVIDER_NPI npi;
	NTSTATUS attach_status, detach_status;
	LONG detached, cleaned;
};

static NTSTATUS NTAPI wsk_attach(HANDLE binding, void *context, NPI_REGISTRATION_INSTANCE *instance)
{
	struct wsk_client *client = context;
	const void *dispatch = NULL;
	void *peer = NULL;

	client->binding = binding;
	CHECK(!memcmp(instance->NpiId, &WSK_NPI, sizeof(WSK_NPI)));
	CHECK(instance->ModuleId && instance->ModuleId->Length == sizeof(NPI_MODULEID));
	if (instance->NpiSpecificCharacteristics)
		client->versions = *(const WSK_PROVIDER_CHARACTERISTICS *)instance->NpiSpecificCharacteristics;
	client->attach_status = NmrClientAttachProvider(binding, client, &client->dispatch, &peer, &dispatch);
	if (!client->attach_status) {
		client->npi.Client = peer;
		client->npi.Dispatch = dispatch;
	}
	return client->attach_status;
}

static NTSTATUS NTAPI wsk_detach(void *context)
{
	struct wsk_client *client = context;

	InterlockedIncrement(&client->detached);
	return client->detach_status;
}

static void NTAPI wsk_cleanup(void *context)
{
	struct wsk_client *client = context;

	InterlockedIncrement(&client->cleaned);
}

static void init_wsk(struct wsk_client *client, USHORT version)
{
	NPI_CLIENT_CHARACTERISTICS characteristics = {
		0, sizeof(characteristics), wsk_attach, wsk_detach, wsk_cleanup,
		{ 0, sizeof(NPI_REGISTRATION_INSTANCE), &WSK_NPI, &client_id, 0, NULL }
	};

	RtlZeroMemory(client, sizeof(*client));
	client->client = characteristics;
	client->dispatch.Version = version;
	client->attach_status = STATUS_PENDING;
}

struct request {
	IRP *irp;
	KEVENT done;
};

static NTSTATUS NTAPI request_done(DEVICE_OBJECT *device, IRP *irp, void *context)
{
	struct request *request = context;

	KeSetEvent(&request->done, IO_NO_INCREMENT, FALSE);
	return STATUS_MORE_PROCESSING_REQUIRED;
}

static IRP *start_request(struct request *request)
{
	KeInitializeEvent(&request->done, NotificationEvent, FALSE);
	request->irp = IoAllocateIrp(1, FALSE);
	IoSetCompletionRoutine(request->irp, request_done, request, TRUE, TRUE, TRUE);
	return request->irp;
}

static NTSTATUS finish_request(struct request *request, ULONG_PTR *information)
{
	LARGE_INTEGER timeout;
	NTSTATUS status;

	timeout.QuadPart = 10000 * -10000ll;
	status = KeWaitForSingleObject(&request->done, Executive, KernelMode, FALSE, &timeout);
	CHECK(!status, "status %lx", status);
	if (status)
		return status;	/* it may still be used */
	status = request->irp->IoStatus.Status;
	if (information)
		*information = request->irp->IoStatus.Information;
	IoFreeIrp(request->irp);
	return status;
}

static WSK_SOCKET *udp_socket(WSK_PROVIDER_NPI *npi, SOCKADDR_IN *addr)
{
	const WSK_PROVIDER_DATAGRAM_DISPATCH *dispatch;
	struct request request;
	ULONG_PTR information;
	WSK_SOCKET *socket;
	NTSTATUS status;

	npi->Dispatch->WskSocket(npi->Client, AF_INET, SOCK_DGRAM, IPPROTO_UDP, WSK_FLAG_DATAGRAM_SOCKET, NULL, NULL,
				 NULL, NULL, NULL, start_request(&request));
	status = finish_request(&request, &information);
	CHECK(!status, "status %lx", status);
	if (status)
		return NULL;
	socket = (WSK_SOCKET *)information;
	dispatch = socket->Dispatch;
	RtlZeroMemory(addr, sizeof(*addr));
	addr->sin_family = AF_INET;
	addr->sin_addr.S_un.S_addr = 0x0100007f;
	dispatch->WskBind(socket, (SOCKADDR *)addr, 0, start_request(&request));
	status = finish_request(&request, NULL);
	CHECK(!status, "status %lx", status);
	dispatch->WskGetLocalAddress(socket, (SOCKADDR *)addr, start_request(&request));
	status = finish_request(&request, NULL);
	CHECK(!status && addr->sin_port, "status %lx", status);
	return socket;
}

static void close_socket(WSK_SOCKET *socket)
{
	const WSK_PROVIDER_DATAGRAM_DISPATCH *dispatch = socket->Dispatch;
	struct request request;
	NTSTATUS status;

	dispatch->Basic.WskCloseSocket(socket, start_request(&request));
	status = finish_request(&request, NULL);
	CHECK(!status, "status %lx", status);
}

/* a datagram to itself */
static void use_socket(WSK_SOCKET *socket, SOCKADDR_IN *addr)
{
	const WSK_PROVIDER_DATAGRAM_DISPATCH *dispatch = socket->Dispatch;
	static char text[] = "hello", answer[16];
	struct request request;
	SOCKADDR_IN from = { 0 };
	ULONG_PTR information = 0;
	ULONG flags, length = 0;
	NTSTATUS status;
	WSK_BUF buf;

	buf.Offset = 0;
	buf.Length = sizeof(text);
	buf.Mdl = IoAllocateMdl(text, sizeof(text), FALSE, FALSE, NULL);
	MmBuildMdlForNonPagedPool(buf.Mdl);
	dispatch->WskSendTo(socket, &buf, 0, (SOCKADDR *)addr, 0, NULL, start_request(&request));
	status = finish_request(&request, &information);
	CHECK(!status && information == sizeof(text), "status %lx, %Id", status, information);
	IoFreeMdl(buf.Mdl);

	buf.Length = sizeof(answer);
	buf.Mdl = IoAllocateMdl(answer, sizeof(answer), FALSE, FALSE, NULL);
	MmBuildMdlForNonPagedPool(buf.Mdl);
	dispatch->WskReceiveFrom(socket, &buf, 0, (SOCKADDR *)&from, &length, NULL, &flags, start_request(&request));
	status = finish_request(&request, &information);
	CHECK(!status && information == sizeof(text), "status %lx, %Id", status, information);
	CHECK(!strcmp(answer, text) && from.sin_port == addr->sin_port);
	IoFreeMdl(buf.Mdl);
}

static void remove_wsk_thread(void *arg)
{
	struct wsk_client *client = arg;
	NTSTATUS status = NmrWaitForClientDeregisterComplete(client->handle);

	CHECK(!status, "status %lx", status);
	add_log('w');
}

static void test_nmr_wsk(void)
{
	struct wsk_client client, second;
	struct request changes;
	SOCKADDR_IN addr;
	WSK_SOCKET *socket;
	NTSTATUS status;
	SIZE_T size;
	void *thread;

	clear_log();
	init_wsk(&client, MAKE_WSK_VERSION(1, 0));
	status = NmrRegisterClient(&client.client, &client, &client.handle);
	CHECK(!status, "status %lx", status);
	CHECK(!client.attach_status, "status %lx", client.attach_status);
	CHECK(client.versions.LowestVersion == MAKE_WSK_VERSION(1, 0) &&
	      client.versions.HighestVersion >= MAKE_WSK_VERSION(1, 0));
	if (client.attach_status)
		goto done;
	CHECK(client.npi.Client != NULL && client.npi.Dispatch->Version >= MAKE_WSK_VERSION(1, 0));

	/* a second one is independent of it */
	init_wsk(&second, MAKE_WSK_VERSION(1, 0));
	status = NmrRegisterClient(&second.client, &second, &second.handle);
	CHECK(!status && !second.attach_status && second.npi.Client != client.npi.Client);
	status = NmrDeregisterClient(second.handle);
	CHECK(status == STATUS_PENDING, "status %lx", status);
	CHECK(second.detached == 1 && second.cleaned == 1);
	status = NmrWaitForClientDeregisterComplete(second.handle);
	CHECK(!status, "status %lx", status);

	/* and one that's too new doesn't get anything */
	init_wsk(&second, MAKE_WSK_VERSION(9, 0));
	status = NmrRegisterClient(&second.client, &second, &second.handle);
	CHECK(!status, "status %lx", status);
	CHECK(second.attach_status == STATUS_NOINTERFACE, "status %lx", second.attach_status);
	NmrDeregisterClient(second.handle);
	NmrWaitForClientDeregisterComplete(second.handle);
	CHECK(!second.detached && !second.cleaned);

	if (!(socket = udp_socket(&client.npi, &addr)))
		goto done;
	use_socket(socket, &addr);
	status = client.npi.Dispatch->WskControlClient(client.npi.Client, WSK_TRANSPORT_LIST_CHANGE, 0, NULL, 0, NULL,
						       &size, start_request(&changes));
	CHECK(status == STATUS_PENDING, "status %lx", status);

	/* the binding stays as long as there's a socket, which can still be used */
	status = NmrDeregisterClient(client.handle);
	CHECK(status == STATUS_PENDING, "status %lx", status);
	CHECK(client.detached == 1 && !client.cleaned);
	status = finish_request(&changes, NULL);
	CHECK(status == STATUS_CANCELLED, "status %lx", status);
	thread = start_thread(remove_wsk_thread, &client);
	sleep_ms(100);
	CHECK_LOG("");
	CHECK(!client.cleaned);
	use_socket(socket, &addr);
	close_socket(socket);
	CHECK(wait_thread(thread, 10000));
	CHECK_LOG("w");
	CHECK(client.cleaned == 1);
	return;
done:
	NmrDeregisterClient(client.handle);
	NmrWaitForClientDeregisterComplete(client.handle);
}

static void deregister_wsk(void *arg)
{
	WskDeregister(arg);
	add_log('w');
}

/* WskDeregister() waits for all that has been captured, which may still be used and given back */
static void test_wsk_registration(void)
{
	static const WSK_CLIENT_DISPATCH dispatch = { MAKE_WSK_VERSION(1, 0) }, new_dispatch = { MAKE_WSK_VERSION(9, 0) };
	static WSK_REGISTRATION registration;	/* see test_nmr_threads() */
	WSK_CLIENT_NPI client = { NULL, &dispatch };
	WSK_PROVIDER_NPI npi, second;
	SOCKADDR_IN addr;
	WSK_SOCKET *socket;
	NTSTATUS status;
	void *thread;

	clear_log();
	status = WskRegister(&client, &registration);
	CHECK(!status, "status %lx", status);
	status = WskCaptureProviderNPI(&registration, WSK_NO_WAIT, &npi);
	CHECK(!status, "status %lx", status);
	status = WskCaptureProviderNPI(&registration, WSK_INFINITE_WAIT, &second);
	CHECK(!status && second.Client == npi.Client && second.Dispatch == npi.Dispatch);
	WskReleaseProviderNPI(&registration);

	thread = start_thread(deregister_wsk, &registration);
	sleep_ms(100);
	CHECK_LOG("");
	status = WskCaptureProviderNPI(&registration, WSK_NO_WAIT, &second);
	CHECK(status == STATUS_DEVICE_NOT_READY, "status %lx", status);
	socket = udp_socket(&npi, &addr);
	WskReleaseProviderNPI(&registration);
	sleep_ms(100);
	CHECK_LOG("");
	if (socket) {
		use_socket(socket, &addr);
		close_socket(socket);
	}
	CHECK(wait_thread(thread, 10000));
	CHECK_LOG("w");
	status = WskCaptureProviderNPI(&registration, WSK_NO_WAIT, &second);
	CHECK(status == STATUS_DEVICE_NOT_READY, "status %lx", status);

	client.Dispatch = &new_dispatch;
	status = WskRegister(&client, &registration);
	CHECK(!status, "status %lx", status);
	status = WskCaptureProviderNPI(&registration, WSK_INFINITE_WAIT, &npi);
	CHECK(status == STATUS_NOINTERFACE, "status %lx", status);
	WskDeregister(&registration);
}

const struct test nmr_tests[] = {
	{ "test_nmr_binding", test_nmr_binding },
	{ "test_nmr_many", test_nmr_many },
	{ "test_nmr_refusal", test_nmr_refusal },
	{ "test_nmr_pending", test_nmr_pending },
	{ "test_nmr_errors", test_nmr_errors },
	{ "test_nmr_attaching", test_nmr_attaching },
	{ "test_nmr_threads", test_nmr_threads },
	{ "test_nmr_wsk", test_nmr_wsk },
	{ "test_wsk_registration", test_wsk_registration },
	{ NULL }
};
