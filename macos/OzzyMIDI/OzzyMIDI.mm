#include "OzzyMIDI.h"
#include "../../engine/shared/ozzy_shared_data.h"
#include "../../common/midi_ump.h"
#include "../Shared/OzzyLog.h"
#include "../Shared/OzzyKextClient.h"
#include "../Shared/ozzy_daemon.h"
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMIDI/CoreMIDI.h>
#include <mach/mach_time.h>
#include <unistd.h>
#include <pthread.h>
#include <atomic>
#include <IOKit/IOKitLib.h>

/*
 * One port per OzzyKext instance, or per device the userspace daemon drives
 * (macos/Shared/ozzy_daemon.h) (a DB4 and a Xone:1D can be connected at the same time).
 * A port keeps its MIDI device when the hardware goes away (it goes offline), so apps keep
 * their connections when the same device comes back.
 *
 * Threads: everything that changes CoreMIDI devices (create, rename, online/offline, dispose)
 * runs on MIDIServer's main run loop, from Start/Stop and a scan timer. MIDIServer calls Stop
 * there while holding its own lock, and those calls take that lock too, so making them on the
 * poll thread deadlocks Stop's join. The poll thread only drains the input rings and calls
 * MIDIReceived.
 */
#define kMaxPorts 8

// MIDI out that doesn't fit the shared ring waits here until the kext has drained it: the
// device takes 2500 bytes/s and the ring holds 1 KB. 64 KB like the official driver's MIDI
// queue (26 s of MIDI).
#define kPendingSize 65536

struct OzzyMidiPort {
	// Connection to one OzzyKext instance or daemon device; shm is null while disconnected
	uint64_t registryID;
	uint32_t locationID;   // USB port: tells two devices of the same model apart
	uint32_t daemonPID;    // the daemon's device (connect is IO_OBJECT_NULL); 0: the kext's
	io_connect_t connect;
	mach_vm_address_t mapAddress;
	mach_vm_size_t mapSize;
	ozzy_shared_memory* shm;
	uint32_t sessionID;

	// CoreMIDI objects, kept across reconnects
	MIDIDeviceRef device;
	MIDIEndpointRef source;
	char name[64];

	// Bumped on every connect, so the poll thread knows to reset its parser
	uint32_t generation;

	// MIDI out waiting for room in the shared ring, oldest first (gPortLock); its dropped
	// bytes are reported once it drains
	struct ozzy_midi_queue pending;
	Byte pendingBuf[kPendingSize];
};

/*
 * MIDI input parser, owned by the poll thread. The device's byte stream may use running
 * status and carries SysEx, but CoreMIDI packets must hold complete messages (or SysEx only),
 * so the bytes go through the shared parser (common/midi_ump.c, also used on Windows) and
 * come back out as complete MIDI 1.0 messages.
 */
struct OzzyMidiParser {
	uint32_t generation;
	struct midi_ump_encoder encoder;
};

static OzzyMidiPort gPorts[kMaxPorts];
static MIDIDriverRef gDriverRef = nullptr;

// Our devices stay in the MIDI setup across MIDIServer restarts (Start gets them back); this
// property is the USB port each was on, to give it back to the same device
static const CFStringRef kLocationProperty = CFSTR("com.ozzy.locationID");

// Held around every use of a port's shared memory and pending MIDI out by Send and the poll
// thread, and while the main thread maps or unmaps it. Never held across a CoreMIDI call.
static pthread_mutex_t gPortLock = PTHREAD_MUTEX_INITIALIZER;

static std::atomic<bool> gThreadShouldRun{false};
static pthread_t gPollThread = nullptr;
static CFRunLoopTimerRef gScanTimer = nullptr;

/* The device of @port for the device in @shm on USB port @locationID: the port's own (renamed if
 * it was another's), else a new one, added to the MIDI setup */
static void SetPortDevice(OzzyMidiPort* port, const ozzy_shared_memory* shm, uint32_t locationID) {
	const char* name = shm->product_name[0] ? shm->product_name : "Ozzy MIDI";
	const char* mfg = shm->manufacturer_name[0] ? shm->manufacturer_name : "Ozzy";
	CFStringRef deviceName = CFStringCreateWithCString(NULL, name, kCFStringEncodingUTF8);
	CFStringRef vendorName = CFStringCreateWithCString(NULL, mfg, kCFStringEncodingUTF8);

	if (port->device) {
		if (deviceName) MIDIObjectSetStringProperty(port->device, kMIDIPropertyName, deviceName);
		if (vendorName) MIDIObjectSetStringProperty(port->device, kMIDIPropertyManufacturer, vendorName);
		MIDIEntityRef ent = MIDIDeviceGetEntity(port->device, 0);
		if (ent && deviceName) MIDIObjectSetStringProperty(ent, kMIDIPropertyName, deviceName);
	} else {
		LogOzzyMIDI("creating device: '%{public}s'", name);
		OSStatus err = MIDIDeviceCreate(gDriverRef, deviceName, vendorName, deviceName, &port->device);
		if (err == noErr) {
			MIDIEntityRef ent;
			/* The entity takes the device's name, so its ports are "Numark V7", not "Numark V7 MIDI":
			 * Serato ties a MIDI port to its USB device by that name */
			MIDIDeviceAddEntity(port->device, deviceName ? deviceName : CFSTR("MIDI"), false, 1, 1, &ent);
			port->source = MIDIEntityGetSource(ent, 0);
			MIDIEndpointSetRefCons(MIDIEntityGetDestination(ent, 0), port, nullptr);
			// Without this the device exists but no client sees it (only a rescan's FindDevices
			// showed it)
			err = MIDISetupAddDevice(port->device);
			if (err != noErr) LogOzzyMIDIError("failed to add the device to the MIDI setup: %{public}d", (int)err);
		} else {
			LogOzzyMIDIError("failed to create device: %{public}d", (int)err);
			port->device = 0;
		}
	}
	if (port->device) {
		MIDIObjectSetIntegerProperty(port->device, kLocationProperty, (SInt32)locationID);
		MIDIObjectSetIntegerProperty(port->device, kMIDIPropertyOffline, 0);
	}
	strlcpy(port->name, name, sizeof(port->name));

	if (deviceName) CFRelease(deviceName);
	if (vendorName) CFRelease(vendorName);
}

/* Close the port's kext connection or daemon mapping; no CoreMIDI calls */
static void UnmapPort(OzzyMidiPort* port) {
	pthread_mutex_lock(&gPortLock);
	if (port->daemonPID) {
		ozzy_daemon_unmap(port->shm);
	} else {
		IOConnectUnmapMemory(port->connect, 0, mach_task_self(), port->mapAddress);
		IOServiceClose(port->connect);
	}
	port->connect = IO_OBJECT_NULL;
	port->daemonPID = 0;
	port->mapAddress = 0;
	port->mapSize = 0;
	port->shm = nullptr;
	port->registryID = 0;
	port->pending.head = port->pending.tail = 0;
	pthread_mutex_unlock(&gPortLock);
}

static void DisconnectPort(OzzyMidiPort* port) {
	if (!port->shm) return;
	UnmapPort(port);
	if (port->device) MIDIObjectSetIntegerProperty(port->device, kMIDIPropertyOffline, 1);
	LogOzzyMIDI("'%{public}s' disconnected", port->name);
}

static bool PortIsConnected(uint64_t registryID) {
	for (int i = 0; i < kMaxPorts; i++)
		if (gPorts[i].shm && gPorts[i].registryID == registryID) return true;
	return false;
}

/* A free port for a device called @name on USB port @locationID: preferably the one it had
 * before (or one of that name from the setup without a USB port: added by a rescan), else an
 * unused one, else any disconnected port (its device gets renamed). */
static OzzyMidiPort* PortForDevice(const char* name, uint32_t locationID) {
	for (int i = 0; i < kMaxPorts; i++)
		if (!gPorts[i].shm && gPorts[i].device && gPorts[i].locationID == locationID &&
		    strcmp(gPorts[i].name, name) == 0) return &gPorts[i];
	for (int i = 0; i < kMaxPorts; i++)
		if (!gPorts[i].shm && gPorts[i].device && gPorts[i].locationID == 0 &&
		    strcmp(gPorts[i].name, name) == 0) return &gPorts[i];
	for (int i = 0; i < kMaxPorts; i++)
		if (!gPorts[i].shm && !gPorts[i].device) return &gPorts[i];
	for (int i = 0; i < kMaxPorts; i++)
		if (!gPorts[i].shm) return &gPorts[i];
	return nullptr;
}

/* Tell the driver MIDI out waits in the ring (gPortLock held): it never blocks */
static void NotifyMidiOut(OzzyMidiPort* port) {
	if (port->daemonPID)
		ozzy_daemon_call(port->locationID, port->sessionID, OZZY_METHOD_MIDI_OUT_PENDING, nullptr, 0, false);
	else
		IOConnectCallScalarMethod(port->connect, OZZY_METHOD_MIDI_OUT_PENDING, NULL, 0, NULL, NULL);
}

/* Give the mapped shared memory of a kext connection (@connect) or daemon device (@daemonPID) a
 * port. False if it isn't usable yet (the caller closes it). */
static bool AttachPort(ozzy_shared_memory* shm, io_connect_t connect, mach_vm_size_t size, uint64_t registryID,
                       uint32_t locationID, uint32_t daemonPID) {
	OzzyMidiPort* port = nullptr;
	if (shm->magic != OZZY_MAGIC || shm->version != OZZY_SHARED_VERSION) {
		LogOzzyMIDIError("SHM magic/version mismatch (version %{public}u, expected %{public}u): reinstall Ozzy",
		                 shm->version, OZZY_SHARED_VERSION);
	} else if (!shm->audio.hardware_present.load()) {
		// Not started yet; try again on the next scan
	} else {
		port = PortForDevice(shm->product_name[0] ? shm->product_name : "Ozzy MIDI", locationID);
		if (!port) LogOzzyMIDIError("too many devices");
	}
	if (!port) return false;

	SetPortDevice(port, shm, locationID);

	pthread_mutex_lock(&gPortLock);
	port->registryID = registryID;
	port->locationID = locationID;
	port->daemonPID = daemonPID;
	port->connect = connect;
	port->mapAddress = (mach_vm_address_t)shm;
	port->mapSize = size;
	port->sessionID = shm->session_id;
	port->generation++;
	port->pending.buf = port->pendingBuf;
	port->pending.mask = kPendingSize - 1;
	port->shm = shm;
	pthread_mutex_unlock(&gPortLock);
	LogOzzyMIDI("connected to '%{public}s' through %{public}s (session: 0x%{public}08X)", port->name,
	            daemonPID ? "the daemon" : "the kext", port->sessionID);
	return true;
}

static void ConnectService(io_service_t service, uint64_t registryID) {
	io_connect_t connect = IO_OBJECT_NULL;
	mach_vm_address_t address = 0;
	mach_vm_size_t size = 0;

	if (IOServiceOpen(service, mach_task_self(), 0, &connect) != KERN_SUCCESS) return;
	kern_return_t kr = IOConnectMapMemory(connect, 0, mach_task_self(), &address, &size, kIOMapAnywhere);
	if (kr != KERN_SUCCESS) {
		LogOzzyMIDIError("failed to map kext memory (0x%{public}x)", kr);
		IOServiceClose(connect);
		return;
	}
	if (!AttachPort((ozzy_shared_memory*)address, connect, size, registryID, OzzyUSBLocationID(service), 0)) {
		IOConnectUnmapMemory(connect, 0, mach_task_self(), address);
		IOServiceClose(connect);
	}
}

/* The userspace daemon's table, kept mapped while the daemon runs (main run loop only) */
static const ozzy_daemon_table* gDaemonTable;

/* The daemon's devices that no port has yet, as the kext's (MIDI-only ones too) */
static void ScanDaemon() {
	if (gDaemonTable && !ozzy_daemon_table_valid(gDaemonTable)) {
		ozzy_daemon_table_close(gDaemonTable);
		gDaemonTable = nullptr;
	}
	if (!gDaemonTable) {
		gDaemonTable = ozzy_daemon_table_open();
		if (gDaemonTable && !ozzy_daemon_table_valid(gDaemonTable)) {
			ozzy_daemon_table_close(gDaemonTable);
			gDaemonTable = nullptr;
		}
		if (!gDaemonTable) return;
		LogOzzyMIDI("userspace daemon found (pid %{public}u)", gDaemonTable->daemon_pid);
	}

	ozzy_daemon_entry entries[OZZY_DAEMON_MAX_DEVICES];
	if (!ozzy_daemon_table_read(gDaemonTable, entries)) return;
	for (const ozzy_daemon_entry& e : entries) {
		if (!e.used || PortIsConnected(e.registry_id)) continue;
		ozzy_shared_memory* shm = ozzy_daemon_map(&e);
		if (shm && !AttachPort(shm, IO_OBJECT_NULL, sizeof(*shm), e.registry_id, e.location_id, gDaemonTable->daemon_pid))
			ozzy_daemon_unmap(shm);
	}
}

/* Connect to OzzyKext instances we don't have yet and drop ports whose device went away */
static void ScanDevices() {
	for (int i = 0; i < kMaxPorts; i++) {
		OzzyMidiPort* port = &gPorts[i];
		if (!port->shm) continue;
		// A daemon that crashed leaves its shared memory as it was: its pid tells
		if (port->shm->magic != OZZY_MAGIC || port->shm->session_id != port->sessionID ||
		    !port->shm->audio.hardware_present.load(std::memory_order_relaxed) ||
		    (port->daemonPID && !ozzy_daemon_alive(port->daemonPID))) {
			DisconnectPort(port);
		}
	}

	io_iterator_t it = IO_OBJECT_NULL;
	if (IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching("OzzyKext"), &it) != KERN_SUCCESS) {
		ScanDaemon();
		return;
	}
	io_service_t service;
	while ((service = IOIteratorNext(it))) {
		uint64_t registryID = 0;
		IORegistryEntryGetRegistryEntryID(service, &registryID);
		if (!PortIsConnected(registryID)) ConnectService(service, registryID);
		IOObjectRelease(service);
	}
	IOObjectRelease(it);
	ScanDaemon();
}

/* A packet list for one drain of the input ring, sent to CoreMIDI when full or done */
struct OzzyMidiInList {
	MIDIEndpointRef source;
	MIDIPacket* packet;
	union {
		MIDIPacketList list;
		Byte bytes[4096];
	};
};

static void InListSend(OzzyMidiInList* in) {
	if (in->list.numPackets) MIDIReceived(in->source, &in->list);
	in->packet = MIDIPacketListInit(&in->list);
}

static void InListAdd(OzzyMidiInList* in, const Byte* data, unsigned int length) {
	if (!length) return;
	MIDITimeStamp now = mach_absolute_time();
	MIDIPacket* packet = MIDIPacketListAdd(&in->list, sizeof(in->bytes), in->packet, now, length, data);
	if (!packet) {
		InListSend(in);
		packet = MIDIPacketListAdd(&in->list, sizeof(in->bytes), in->packet, now, length, data);
	}
	if (packet) in->packet = packet;
}

/* Drain the port's midiIn ring into CoreMIDI. Returns true if there was data. */
static bool DrainInput(OzzyMidiPort* port, OzzyMidiParser* parser) {
	Byte bytes[OZZY_MIDI_RING_SIZE];
	uint32_t count = 0;

	// Copy the ring out under the lock, so the main thread can't unmap it meanwhile
	pthread_mutex_lock(&gPortLock);
	ozzy_shared_memory* shm = port->shm;
	MIDIEndpointRef source = port->source;
	uint32_t generation = port->generation;
	if (shm) count = ozzy_midi_ring_pop(&shm->midi_in, bytes, sizeof(bytes));
	pthread_mutex_unlock(&gPortLock);

	if (parser->generation != generation) {
		*parser = OzzyMidiParser{};
		parser->generation = generation;
	}
	if (!count || !source) return count != 0;

	OzzyMidiInList in;
	in.source = source;
	in.packet = MIDIPacketListInit(&in.list);

	for (uint32_t i = 0; i < count; i++) {
		uint32_t words[MIDI_UMP_ENCODE_MAX_WORDS];
		unsigned int n = midi_ump_encode_byte(&parser->encoder, 0, bytes[i], words);

		for (unsigned int w = 0; w < n; w += midi_ump_words(words[w])) {
			uint8_t msg[8];
			InListAdd(&in, msg, midi_ump_decode(&words[w], msg));
		}
	}
	InListSend(&in);
	return true;
}

/* Move waiting MIDI out into the shared ring as the kext drains it. Returns true if any moved. */
static bool FlushMidiOut(OzzyMidiPort* port) {
	uint32_t dropped = 0;

	pthread_mutex_lock(&gPortLock);
	bool moved = port->shm && ozzy_midi_queue_pending(&port->pending) &&
	             ozzy_midi_queue_write(&port->shm->midi_out, &port->pending, nullptr, 0);
	if (moved) NotifyMidiOut(port);
	if (!ozzy_midi_queue_pending(&port->pending)) {
		dropped = port->pending.dropped;
		port->pending.dropped = 0;
	}
	pthread_mutex_unlock(&gPortLock);

	if (dropped) LogOzzyMIDIError("'%{public}s': MIDI out queue drained, %{public}u bytes were dropped", port->name, dropped);
	return moved;
}

static void* MidiInputPollThread(void* arg) {
	LogOzzyMIDI("poll thread started");
	OzzyMidiParser parsers[kMaxPorts] = {};

	while (gThreadShouldRun.load()) {
		bool didWork = false;
		for (int i = 0; i < kMaxPorts; i++) {
			didWork |= DrainInput(&gPorts[i], &parsers[i]);
			didWork |= FlushMidiOut(&gPorts[i]);
		}
		if (!didWork) usleep(500);
	}
	return NULL;
}

static void ScanTimerFired(CFRunLoopTimerRef, void*) {
	ScanDevices();
}

static OSStatus FindDevices(MIDIDriverRef self, MIDIDeviceListRef devList) {
	for (int i = 0; i < kMaxPorts; i++) {
		if (gPorts[i].device) MIDIDeviceListAddDevice(devList, gPorts[i].device);
	}
	return noErr;
}
static OSStatus Configure(MIDIDriverRef, MIDIDeviceRef) { return noErr; }
static OSStatus EnableSource(MIDIDriverRef, MIDIEndpointRef, Boolean) { return noErr; }
static OSStatus Flush(MIDIDriverRef, MIDIEndpointRef, void*, void*) { return noErr; }
static OSStatus Monitor(MIDIDriverRef, MIDIEndpointRef, const MIDIPacketList*) { return noErr; }

static void CopyName(MIDIObjectRef obj, char* buf, size_t size) {
	CFStringRef name = nullptr;
	buf[0] = 0;
	MIDIObjectGetStringProperty(obj, kMIDIPropertyName, &name);
	if (name) {
		CFStringGetCString(name, buf, (CFIndex)size, kCFStringEncodingUTF8);
		CFRelease(name);
	}
}

/* One of our devices from the setup takes a port, offline until its hardware is found. A second
 * device for the same name and USB port is a duplicate and goes. */
static void AdoptDevice(MIDIDeviceRef dev) {
	char name[64];
	SInt32 location = 0;
	CopyName(dev, name, sizeof(name));
	MIDIObjectGetIntegerProperty(dev, kLocationProperty, &location);
	for (int i = 0; i < kMaxPorts; i++) {
		if (gPorts[i].device == dev) return;
		if (gPorts[i].device && gPorts[i].locationID == (uint32_t)location && strcmp(gPorts[i].name, name) == 0) {
			OSStatus err = MIDISetupRemoveDevice(dev);
			LogOzzyMIDI("removing a duplicate of '%{public}s' from the MIDI setup: %{public}d", name, (int)err);
			return;
		}
	}
	OzzyMidiPort* port = nullptr;
	for (int i = 0; i < kMaxPorts && !port; i++)
		if (!gPorts[i].device) port = &gPorts[i];
	if (!port || MIDIDeviceGetNumberOfEntities(dev) < 1) return;
	MIDIEntityRef ent = MIDIDeviceGetEntity(dev, 0);
	if (MIDIEntityGetNumberOfSources(ent) < 1 || MIDIEntityGetNumberOfDestinations(ent) < 1) return;

	strlcpy(port->name, name, sizeof(port->name));
	port->device = dev;
	port->locationID = (uint32_t)location;
	port->source = MIDIEntityGetSource(ent, 0);
	MIDIEndpointSetRefCons(MIDIEntityGetDestination(ent, 0), port, nullptr);
	MIDIObjectSetIntegerProperty(dev, kMIDIPropertyOffline, 1);
	LogOzzyMIDI("'%{public}s' from the MIDI setup", port->name);
}

/* Start: our devices already in the setup (from an earlier MIDIServer run, @devList) take ports;
 * ScanDevices gives each back to its device. Devices with our location property but no driver
 * owner are from builds that set kMIDIPropertyDriverOwner to a number: MIDIServer doesn't hand
 * them back, won't let us remove them, and setting the owner again doesn't make their endpoints
 * ours. They stay offline; Audio MIDI Setup can delete them. */
static void AdoptDevices(MIDIDeviceListRef devList) {
	ItemCount count = devList ? MIDIDeviceListGetNumberOfDevices(devList) : 0;
	for (ItemCount d = 0; d < count; d++)
		AdoptDevice(MIDIDeviceListGetDevice(devList, d));

	for (ItemCount i = 0; i < MIDIGetNumberOfDevices(); i++) {
		MIDIDeviceRef dev = MIDIGetDevice(i);
		SInt32 location = 0;
		CFStringRef owner = nullptr;
		if (MIDIObjectGetIntegerProperty(dev, kLocationProperty, &location) != noErr) continue;
		if (MIDIObjectGetStringProperty(dev, kMIDIPropertyDriverOwner, &owner) == noErr && owner) {
			CFRelease(owner);
			continue;
		}
		char name[64];
		CopyName(dev, name, sizeof(name));
		LogOzzyMIDI("'%{public}s' in the MIDI setup is from an older build; delete it in Audio MIDI Setup", name);
	}
}

static OSStatus Start(MIDIDriverRef self, MIDIDeviceListRef devList) {
	gDriverRef = self;
	AdoptDevices(devList);
	ScanDevices();
	if (!gScanTimer) {
		// Look for new and departed devices every 50 ms
		gScanTimer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 0.05, 0.05, 0, 0, ScanTimerFired, NULL);
		CFRunLoopAddTimer(CFRunLoopGetMain(), gScanTimer, kCFRunLoopCommonModes);
	}
	if (!gThreadShouldRun.load()) {
		gThreadShouldRun.store(true);
		pthread_create(&gPollThread, NULL, MidiInputPollThread, NULL);
	}
	return noErr;
}

static OSStatus Stop(MIDIDriverRef self) {
	if (gScanTimer) {
		CFRunLoopTimerInvalidate(gScanTimer);
		CFRelease(gScanTimer);
		gScanTimer = nullptr;
	}
	if (gThreadShouldRun.load()) {
		gThreadShouldRun.store(false);
		pthread_join(gPollThread, NULL);
		gPollThread = nullptr;
	}
	// Only close the kext connections. MIDIServer stops its drivers when it shuts down, and
	// changing or disposing devices that are in the setup then crashes it (in whichever
	// driver it stops next); the devices stay in the setup as they are.
	for (int i = 0; i < kMaxPorts; i++) {
		if (gPorts[i].shm) UnmapPort(&gPorts[i]);
	}
	ozzy_daemon_table_close(gDaemonTable);
	gDaemonTable = nullptr;
	return noErr;
}

/* Queue the bytes for the kext (ozzy_midi_queue_write), then tell it. Ploytec devices pick them up
 * with the next PCM packet anyway; the Xone:1D sends only when told. */
static OSStatus Send(MIDIDriverRef self, const MIDIPacketList *pktlist, void *destRefCon1, void *destRefCon2) {
	OzzyMidiPort* port = (OzzyMidiPort*)destRefCon1;
	if (!port) return kMIDINoConnection;

	pthread_mutex_lock(&gPortLock);
	if (!port->shm) {
		pthread_mutex_unlock(&gPortLock);
		return kMIDINoConnection;
	}

	uint32_t droppedBefore = port->pending.dropped;
	const MIDIPacket *packet = &pktlist->packet[0];
	for (unsigned int i = 0; i < pktlist->numPackets; ++i) {
		ozzy_midi_queue_write(&port->shm->midi_out, &port->pending, packet->data, packet->length);
		packet = MIDIPacketNext(packet);
	}
	NotifyMidiOut(port);
	bool startedDropping = droppedBefore == 0 && port->pending.dropped != 0;
	pthread_mutex_unlock(&gPortLock);

	if (startedDropping) LogOzzyMIDIError("'%{public}s': MIDI out queue full (64 KB), dropping", port->name);
	return noErr;
}

static HRESULT QueryInterface(void* self, REFIID iid, void** out) {
	CFUUIDBytes interfaceBytes = CFUUIDGetUUIDBytes(kOzzyInterfaceUUID);
	if (memcmp(&iid, &interfaceBytes, sizeof(REFIID)) == 0) {
		*out = self;
		((OzzyMIDIDriver*)self)->_refCount++;
		return 0;
	}
	*out = NULL;
	return 0x80004002;
}
static ULONG AddRef(void* self) { return ++((OzzyMIDIDriver*)self)->_refCount; }
static ULONG Release(void* self) {
	OzzyMIDIDriver* driver = (OzzyMIDIDriver*)self;
	if (--driver->_refCount == 0) { free(driver); return 0; }
	return driver->_refCount;
}

static MIDIDriverInterface gOzzyInterfaceTable = {
	NULL, QueryInterface, AddRef, Release, FindDevices, Start, Stop, Configure, Send, EnableSource, Flush, Monitor
};

extern "C" {
	__attribute__((visibility("default")))
	void* OzzyMIDIFactory(CFAllocatorRef allocator, CFUUIDRef typeID) {
		if (CFEqual(typeID, kOzzyMIDIDriverTypeID)) {
			OzzyMIDIDriver* driver = (OzzyMIDIDriver*)calloc(1, sizeof(OzzyMIDIDriver));
			driver->_vtbl = &gOzzyInterfaceTable;
			driver->_refCount = 1;
			return driver;
		}
		return NULL;
	}
}
