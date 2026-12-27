// CFLAGS: -target i386-apple-macos10.13 -U__DARWIN_ONLY_UNIX_CONFORMANCE -framework IOKit -framework CoreFoundation
/*
 * Copyright (C) 2026 Lubos Dolezel
 *
 * IOKit notification messages from the little-endian iokitd, read by IODispatchCalloutFromMessage()
 * and OSGetNotificationFromMessage(). Must pass for programs of either byte order and pointer size.
 * The test sends itself the messages iokitd would send, laid out as in iokitd's
 * IOServiceNotification.mm, IOInterestNotification.mm and IOAsyncCompletion.cpp: everything after
 * the mach header and the port descriptor is stored little-endian. Needs no device and no iokitd.
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/OSMessageNotification.h>
#include <libkern/OSByteOrder.h>
#include <mach/mach.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* values whose bytes all differ, cut to the pointer size */
#define REFCON ((uintptr_t) 0x0102030411223344ULL)
#define RESERVED ((uintptr_t) 0x0506070855667788ULL)
#define ARG(i) ((uintptr_t) 0x1a2b3c4d5e6f7081ULL + (i) * (uintptr_t) 0x01010101)
#define RESULT ((IOReturn) 0x21324354)
#define MESSAGE_TYPE 0x31425364u
#define CONTENT 0x41526374u
static const char *current = "setup";
static int failed, calls, good;
static mach_port_t wake, notifier, provider;
static IONotificationPortRef port;
static uint32_t message[128];
static size_t words;

static void onSignal(int sig)
{
	const char *why = sig == SIGALRM ? " (timeout)\nFAIL\n" : " (crash)\nFAIL\n";
	write(1, "FAIL: ", 6);
	write(1, current, strlen(current));
	write(1, why, strlen(why));
	_exit(1);
}

static void report(int ok)
{
	if (!ok) {
		printf("FAIL: %s\n", current);
		failed = 1;
	}
}

static void onMatching(void *refcon, io_iterator_t it)
{
	calls++;
	good = refcon == (void *) REFCON && it == notifier;
}

static void onInterest(void *refcon, io_service_t service, natural_t type, void *arg)
{
	calls++;
	good = refcon == (void *) REFCON && service == provider && type == MESSAGE_TYPE && arg == (void *) ARG(0);
}

static void onAsync0(void *refcon, IOReturn result)
{
	calls++;
	good = refcon == (void *) REFCON && result == RESULT;
}

static void onAsync1(void *refcon, IOReturn result, void *a0)
{
	onAsync0(refcon, result);
	good = good && a0 == (void *) ARG(0);
}

static void onAsync2(void *refcon, IOReturn result, void *a0, void *a1)
{
	onAsync1(refcon, result, a0);
	good = good && a1 == (void *) ARG(1);
}

static void onAsyncN(void *refcon, IOReturn result, void **args, uint32_t count)
{
	uint32_t i;
	void *a;
	onAsync0(refcon, result);
	good = good && count == 3;
	/* memcpy: the arguments are not pointer aligned on 64-bit */
	for (i = 0; good && i < count; i++)
		good = memcpy(&a, (char *) args + i * sizeof(a), sizeof(a)) && a == (void *) ARG(i);
}

static void put32(uint32_t value)
{
	message[words++] = OSSwapHostToLittleInt32(value);
}

static void putWord(uintptr_t value)
{
#ifdef __LP64__
	uint64_t little = OSSwapHostToLittleInt64(value);
	memcpy(&message[words], &little, sizeof(little));
	words += 2;
#else
	put32(value);
#endif
}

static void start(mach_msg_bits_t bits, mach_port_t local)
{
	mach_msg_header_t *head = (mach_msg_header_t *) message;
	memset(message, 0, sizeof(message));
	head->msgh_bits = bits;
	head->msgh_remote_port = wake;
	head->msgh_local_port = local;
	head->msgh_id = kOSNotificationMessageID;
	words = sizeof(*head) / 4;
}

/* OSNotificationHeader(64): content size, type and the eight reference words */
static void putHeader(uint32_t size, uint32_t type, void *callback)
{
	int i;
	put32(size);
	put32(type);
	for (i = 0; i < 8; i++) {
		putWord(i == kIOMatchingCalloutFuncIndex ? (uintptr_t) callback
			: i == kIOMatchingCalloutRefconIndex ? REFCON : i == 0 ? RESERVED : 0);
	}
}

static int sendMessage(void)
{
	mach_msg_header_t *head = (mach_msg_header_t *) message;
	calls = good = 0;
	head->msgh_size = words * 4;
	return mach_msg(head, MACH_SEND_MSG | MACH_SEND_TIMEOUT, head->msgh_size, 0,
		MACH_PORT_NULL, 1000, MACH_PORT_NULL) == KERN_SUCCESS;
}

static void deliver(void)
{
	int sent = sendMessage(), i;
	for (i = 0; sent && !calls && i < 10; i++)
		CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.1, true);
	report(sent && calls == 1 && good);
}

static void startMatching(uint32_t type, uint32_t contentSize)
{
	/* the local port arrives as the remote port: the notification that fired */
	start(MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, MACH_MSG_TYPE_MAKE_SEND), notifier);
	putHeader(contentSize, type, (void *) onMatching);
}

static void testInterest(void)
{
	mach_msg_body_t *body;
	mach_msg_port_descriptor_t *descriptor;
	current = "interest";
	start(MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, MACH_MSG_TYPE_MAKE_SEND), notifier);
	body = (mach_msg_body_t *) &message[words];
	body->msgh_descriptor_count = 1;
	descriptor = (mach_msg_port_descriptor_t *) (body + 1);
	descriptor->name = provider;
	descriptor->disposition = MACH_MSG_TYPE_MAKE_SEND;
	descriptor->type = MACH_MSG_PORT_DESCRIPTOR;
	words += (sizeof(*body) + sizeof(*descriptor)) / 4;
	/* iokitd reports 64 bytes of argument plus the content structure */
	putHeader(64 + 4 + 8, kIOServiceMessageNotificationType, (void *) onInterest);
	put32(MESSAGE_TYPE);
	putWord(ARG(0));
	deliver();
}

static void testAsync(int count)
{
	static const char *const names[] = { "async 0 args", "async 1 arg", "async 2 args", "async 3 args" };
	void *const callbacks[] = { (void *) onAsync0, (void *) onAsync1, (void *) onAsync2, (void *) onAsyncN };
	int i;
	current = names[count];
	start(MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0), MACH_PORT_NULL);
	putHeader(sizeof(IOReturn) + count * sizeof(uintptr_t), kIOAsyncCompletionNotificationType, callbacks[count]);
	put32(RESULT);
	for (i = 0; i < count; i++)
		putWord(ARG(i));
	deliver();
}

static void testGetNotification(void)
{
	static union { mach_msg_header_t head; uint32_t space[128]; } received;
	int i, ok, sent;
	current = "OSGetNotificationFromMessage";
	startMatching(kIOServiceMatchedNotificationType, 4);
	put32(CONTENT);
	ok = sent = sendMessage() && mach_msg(&received.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(received),
		wake, 1000, MACH_PORT_NULL) == KERN_SUCCESS;
	for (i = 0; ok && i < 2; i++) {
		uint32_t type = 0, content = 0;
		uintptr_t reference = 0;
		void *data = NULL;
		vm_size_t size = 0;
		ok = OSGetNotificationFromMessage(&received.head, 0, &type, &reference, &data, &size) == KERN_SUCCESS
			&& type == kIOServiceMatchedNotificationType && reference == RESERVED && size == 4 && data != NULL;
		if (ok)
			memcpy(&content, data, 4);
		ok = ok && content == CONTENT;
	}
	report(ok);
	if (!sent)
		return;
	current = "dispatch after OSGetNotificationFromMessage";
	IODispatchCalloutFromMessage(NULL, &received.head, port);
	report(calls == 1 && good);
}

int main(void)
{
	static const int signals[] = { SIGSEGV, SIGBUS, SIGILL, SIGALRM };
	int i;
	setvbuf(stdout, NULL, _IONBF, 0);
	for (i = 0; i < 4; i++)
		signal(signals[i], onSignal);
	alarm(20);

	port = IONotificationPortCreate(MACH_PORT_NULL);
	if (port == NULL
		|| mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &notifier) != KERN_SUCCESS
		|| mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &provider) != KERN_SUCCESS
		/* the callback is skipped unless a send right is left besides the one in the message */
		|| mach_port_insert_right(mach_task_self(), notifier, notifier, MACH_MSG_TYPE_MAKE_SEND) != KERN_SUCCESS) {
		printf("FAIL: %s\nFAIL\n", current);
		return 1;
	}
	wake = IONotificationPortGetMachPort(port);
	CFRunLoopAddSource(CFRunLoopGetCurrent(), IONotificationPortGetRunLoopSource(port), kCFRunLoopDefaultMode);

	for (i = 0; i < 2; i++) {
		current = i ? "terminated" : "first match";
		startMatching(i ? kIOServiceTerminatedNotificationType : kIOServiceMatchedNotificationType, 0);
		deliver();
	}
	testInterest();
	for (i = 0; i <= 3; i++)
		testAsync(i);
	testGetNotification();
	printf(failed ? "FAIL\n" : "PASS\n");
	return failed;
}
