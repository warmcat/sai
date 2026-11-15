/*
 * sai-vz - runs a macOS VM for sai-virt, with Apple's Virtualization.framework
 *
 * Copyright (C) 2019 - 2026 Andy Green <andy@warmcat.com>
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation:
 *  version 2.1 of the License.
 *
 * The framework is only for Objective-C and Swift, and a VM only lives as long
 * as the process that started it, so sai-virt (src/virt/v-vz.c) runs each of
 * its VMs with one of these.  It's also how the basis VMs those are cloned
 * from are made and looked after:
 *
 *   sai-vz ipsw-url
 *	Says where to download the newest macOS this Mac can run in a VM.
 *
 *   sai-vz install <bundle> <ipsw> [--disk-gb n] [--cpus n] [--memory-mb n]
 *	Makes a new basis VM in directory <bundle>, installing macOS in it
 *	from the restore image <ipsw>.
 *
 *   sai-vz run <bundle>
 *	Runs a VM in a window, eg, a basis VM, to set it up.
 *
 *   sai-vz boot <dir> --mac <mac> --lock-fd <n>
 *	What sai-virt runs: a VM it cloned in <dir>, without a window, with
 *	its NIC's MAC <mac>, holding the lock sai-virt took for it on fd <n>
 *	for as long as it runs.  SIGTERM stops the VM, and then us.  When the
 *	VM stops by itself, we exit.
 *
 * A VM is a directory, see v-vz.c:
 *
 *   disk.img      the VM's disk
 *   aux.img       its macOS auxiliary storage (its NVRAM)
 *   hw-model      the hardware model it was installed for
 *   machine-id    its machine identifier
 *   config.json   {"cpus": n, "memory_mb": n}
 *   lock          held by whatever runs it
 */

#import <Foundation/Foundation.h>
#import <AppKit/AppKit.h>
#import <Virtualization/Virtualization.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>
#include <sys/file.h>
#include <sys/stat.h>

#define SAIVZ_MB		(1024ull * 1024ull)
#define SAIVZ_GB		(1024ull * SAIVZ_MB)

static VZVirtualMachine *saivz_vm;
static id saivz_keep[4];	/* what has to live as long as the VM */
static int saivz_stopping;

static void
saivz_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static void
saivz_log(const char *fmt, ...)
{
	char ts[32];
	time_t t = time(NULL);
	struct tm tm;
	va_list ap;

	localtime_r(&t, &tm);
	strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);

	fprintf(stderr, "%s sai-vz[%d]: ", ts, (int)getpid());
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
	fflush(stderr);
}

static const char *
saivz_err(NSError *e)
{
	return e ? e.localizedDescription.UTF8String : "unknown error";
}

static NSURL *
saivz_file(NSString *dir, NSString *name)
{
	return [NSURL fileURLWithPath:[dir stringByAppendingPathComponent:name]];
}

static int
saivz_number(const char *s, unsigned long long *v)
{
	char *end;

	errno = 0;
	*v = strtoull(s, &end, 10);

	return errno || end == s || *end || !*v;
}

/*
 * Take the VM directory's lock for as long as we run, so nothing else runs it,
 * and sai-virt doesn't clone a basis VM's disk while it's in use.  Returns the
 * fd, or -1.
 */

static int
saivz_lock(NSString *dir)
{
	const char *path = [dir stringByAppendingPathComponent:@"lock"].UTF8String;
	int fd;

	fd = open(path, O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0) {
		saivz_log("unable to open %s: %s", path, strerror(errno));
		return -1;
	}

	if (flock(fd, LOCK_EX | LOCK_NB)) {
		saivz_log("%s is in use: %s", path, errno == EWOULDBLOCK ?
			  "something is running the VM already" :
			  strerror(errno));
		close(fd);
		return -1;
	}

	return fd;
}

/*
 * config.json: how many cpus and how much memory, within what the framework
 * allows
 */

static int
saivz_read_config(NSString *dir, NSUInteger *cpus, uint64_t *memory)
{
	NSData *d = [NSData dataWithContentsOfURL:saivz_file(dir, @"config.json")];
	NSNumber *nc, *nm;
	NSError *e = nil;
	id j;

	if (!d) {
		saivz_log("no config.json in %s", dir.UTF8String);
		return 1;
	}

	j = [NSJSONSerialization JSONObjectWithData:d options:0 error:&e];
	if (![j isKindOfClass:[NSDictionary class]]) {
		saivz_log("config.json in %s isn't a JSON object: %s",
			  dir.UTF8String, saivz_err(e));
		return 1;
	}

	nc = ((NSDictionary *)j)[@"cpus"];
	nm = ((NSDictionary *)j)[@"memory_mb"];
	if (![nc isKindOfClass:[NSNumber class]] ||
	    ![nm isKindOfClass:[NSNumber class]] ||
	    nc.longLongValue <= 0 || nm.longLongValue <= 0) {
		saivz_log("config.json in %s needs \"cpus\" and \"memory_mb\"",
			  dir.UTF8String);
		return 1;
	}

	*cpus = nc.unsignedIntegerValue;
	if (*cpus < VZVirtualMachineConfiguration.minimumAllowedCPUCount)
		*cpus = VZVirtualMachineConfiguration.minimumAllowedCPUCount;
	if (*cpus > VZVirtualMachineConfiguration.maximumAllowedCPUCount)
		*cpus = VZVirtualMachineConfiguration.maximumAllowedCPUCount;

	*memory = nm.unsignedLongLongValue * SAIVZ_MB;
	if (*memory < VZVirtualMachineConfiguration.minimumAllowedMemorySize)
		*memory = VZVirtualMachineConfiguration.minimumAllowedMemorySize;
	if (*memory > VZVirtualMachineConfiguration.maximumAllowedMemorySize)
		*memory = VZVirtualMachineConfiguration.maximumAllowedMemorySize;

	return 0;
}

/*
 * The VM in dir as the framework wants it described.  mac is its NIC's MAC,
 * or nil for a random one.  An ephemeral VM's disk writes needn't ever reach
 * the disk: it's deleted when the VM stops.
 */

static VZVirtualMachineConfiguration *
saivz_config(NSString *dir, NSString *mac, BOOL ephemeral)
{
	VZVirtioNetworkDeviceConfiguration *net;
	VZDiskImageStorageDeviceAttachment *att;
	VZMacGraphicsDeviceConfiguration *gfx;
	VZVirtualMachineConfiguration *cfg;
	VZMacPlatformConfiguration *plat;
	VZMacMachineIdentifier *mid;
	VZMacHardwareModel *hwm;
	NSError *e = nil;
	NSUInteger cpus;
	uint64_t memory;
	NSData *d;

	if (saivz_read_config(dir, &cpus, &memory))
		return nil;

	d = [NSData dataWithContentsOfURL:saivz_file(dir, @"hw-model")];
	hwm = d ? [[VZMacHardwareModel alloc] initWithDataRepresentation:d] : nil;
	if (!hwm) {
		saivz_log("no usable hw-model in %s", dir.UTF8String);
		return nil;
	}
	if (!hwm.supported) {
		saivz_log("this Mac can't run the hardware model of %s",
			  dir.UTF8String);
		return nil;
	}

	d = [NSData dataWithContentsOfURL:saivz_file(dir, @"machine-id")];
	mid = d ? [[VZMacMachineIdentifier alloc] initWithDataRepresentation:d] :
		  nil;
	if (!mid) {
		saivz_log("no usable machine-id in %s", dir.UTF8String);
		return nil;
	}

	plat = [[VZMacPlatformConfiguration alloc] init];
	plat.hardwareModel = hwm;
	plat.machineIdentifier = mid;
	plat.auxiliaryStorage = [[VZMacAuxiliaryStorage alloc]
				 initWithURL:saivz_file(dir, @"aux.img")];

	cfg = [[VZVirtualMachineConfiguration alloc] init];
	cfg.platform = plat;
	cfg.bootLoader = [[VZMacOSBootLoader alloc] init];
	cfg.CPUCount = cpus;
	cfg.memorySize = memory;

	att = [[VZDiskImageStorageDeviceAttachment alloc]
		initWithURL:saivz_file(dir, @"disk.img")
		   readOnly:NO
		cachingMode:VZDiskImageCachingModeAutomatic
	synchronizationMode:ephemeral ? VZDiskImageSynchronizationModeNone :
					VZDiskImageSynchronizationModeFull
		      error:&e];
	if (!att) {
		saivz_log("unable to use disk.img in %s: %s", dir.UTF8String,
			  saivz_err(e));
		return nil;
	}
	cfg.storageDevices = @[ [[VZVirtioBlockDeviceConfiguration alloc]
				 initWithAttachment:att] ];

	/*
	 * The framework's NAT: macOS's DHCP server gives the VM its address,
	 * which sai-virt finds by the MAC in /var/db/dhcpd_leases
	 */
	net = [[VZVirtioNetworkDeviceConfiguration alloc] init];
	net.attachment = [[VZNATNetworkDeviceAttachment alloc] init];
	if (mac) {
		VZMACAddress *m = [[VZMACAddress alloc] initWithString:mac];

		if (!m) {
			saivz_log("bad MAC %s", mac.UTF8String);
			return nil;
		}
		net.MACAddress = m;
	}
	cfg.networkDevices = @[ net ];

	/* macOS wants a display even when nobody looks at it */
	gfx = [[VZMacGraphicsDeviceConfiguration alloc] init];
	gfx.displays = @[ [[VZMacGraphicsDisplayConfiguration alloc]
			   initWithWidthInPixels:1920 heightInPixels:1080
				   pixelsPerInch:80] ];
	cfg.graphicsDevices = @[ gfx ];
	cfg.keyboards = @[ [[VZUSBKeyboardConfiguration alloc] init] ];
	cfg.pointingDevices = @[ [[VZUSBScreenCoordinatePointingDeviceConfiguration
				   alloc] init] ];
	cfg.entropyDevices = @[ [[VZVirtioEntropyDeviceConfiguration alloc]
				 init] ];
	cfg.memoryBalloonDevices = @[
		[[VZVirtioTraditionalMemoryBalloonDeviceConfiguration alloc]
		 init] ];

	if (![cfg validateWithError:&e]) {
		saivz_log("the VM in %s isn't valid: %s", dir.UTF8String,
			  saivz_err(e));
		return nil;
	}

	return cfg;
}

@interface SaiVzDelegate : NSObject <VZVirtualMachineDelegate,
				     NSWindowDelegate,
				     NSApplicationDelegate>
@end

@implementation SaiVzDelegate

- (void)guestDidStopVirtualMachine:(VZVirtualMachine *)vm
{
	saivz_log("the VM stopped");
	exit(0);
}

- (void)virtualMachine:(VZVirtualMachine *)vm didStopWithError:(NSError *)e
{
	saivz_log("the VM stopped with an error: %s", saivz_err(e));
	exit(1);
}

/* closing the window asks the guest to shut down, like the power button */

- (BOOL)windowShouldClose:(NSWindow *)w
{
	NSError *e = nil;

	if (saivz_vm.canRequestStop && [saivz_vm requestStopWithError:&e])
		saivz_log("asked the guest to shut down");
	else
		saivz_log("unable to ask the guest to shut down: %s",
			  saivz_err(e));

	return NO;
}

@end

/* sai-virt, or somebody, wants the VM gone now */

static void
saivz_stop(void)
{
	if (saivz_stopping++)
		return;

	saivz_log("stopping the VM");

	if (!saivz_vm || !saivz_vm.canStop)
		/* the VM goes with us */
		exit(0);

	[saivz_vm stopWithCompletionHandler:^(NSError *e) {
		if (e)
			saivz_log("stopping the VM failed: %s", saivz_err(e));
		exit(e ? 1 : 0);
	}];
}

static void
saivz_on_signals(void)
{
	static const int sigs[] = { SIGTERM, SIGINT, SIGHUP };
	size_t n;

	for (n = 0; n < sizeof(sigs) / sizeof(sigs[0]); n++) {
		dispatch_source_t s;

		signal(sigs[n], SIG_IGN);
		s = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL,
					   (uintptr_t)sigs[n], 0,
					   dispatch_get_main_queue());
		dispatch_source_set_event_handler(s, ^{
			saivz_stop();
		});
		dispatch_resume(s);
		saivz_keep[n] = s;
	}
}

static int
saivz_start(VZVirtualMachineConfiguration *cfg, SaiVzDelegate *del)
{
	saivz_vm = [[VZVirtualMachine alloc] initWithConfiguration:cfg];
	saivz_vm.delegate = del;

	[saivz_vm startWithCompletionHandler:^(NSError *e) {
		if (e) {
			saivz_log("the VM didn't start: %s", saivz_err(e));
			exit(1);
		}
		saivz_log("the VM started");
	}];

	return 0;
}

static int
saivz_cmd_boot(int argc, const char **argv)
{
	NSString *dir, *mac = nil;
	VZVirtualMachineConfiguration *cfg;
	unsigned long long v;
	SaiVzDelegate *del;
	int n, lockfd = -1;

	if (argc < 3)
		return 2;
	dir = @(argv[2]);

	for (n = 3; n + 1 < argc; n += 2) {
		if (!strcmp(argv[n], "--mac"))
			mac = @(argv[n + 1]);
		else if (!strcmp(argv[n], "--lock-fd") &&
			 !saivz_number(argv[n + 1], &v) && v < 65536)
			lockfd = (int)v;
		else
			return 2;
	}

	/*
	 * The lock sai-virt took for us: it's how it knows we run.  It's
	 * ours as well as its, so taking it again works, if it is that.
	 */
	if (lockfd < 0 || flock(lockfd, LOCK_EX | LOCK_NB)) {
		saivz_log("not given the VM's lock");
		return 1;
	}
	fcntl(lockfd, F_SETFD, FD_CLOEXEC);

	cfg = saivz_config(dir, mac, YES);
	if (!cfg)
		return 1;

	del = [[SaiVzDelegate alloc] init];
	saivz_keep[3] = del;
	saivz_on_signals();

	saivz_log("booting %s, mac %s, %u cpus, %llu MiB", dir.UTF8String,
		  mac ? mac.UTF8String : "random", (unsigned int)cfg.CPUCount,
		  (unsigned long long)(cfg.memorySize / SAIVZ_MB));

	saivz_start(cfg, del);
	dispatch_main();
}

static int
saivz_cmd_run(int argc, const char **argv)
{
	VZVirtualMachineConfiguration *cfg;
	VZVirtualMachineView *view;
	SaiVzDelegate *del;
	NSApplication *app;
	NSWindow *win;
	NSString *dir;

	if (argc != 3)
		return 2;
	dir = @(argv[2]);

	if (saivz_lock(dir) < 0)
		return 1;

	cfg = saivz_config(dir, nil, NO);
	if (!cfg)
		return 1;

	app = [NSApplication sharedApplication];
	app.activationPolicy = NSApplicationActivationPolicyRegular;
	del = [[SaiVzDelegate alloc] init];
	app.delegate = del;

	saivz_start(cfg, del);

	view = [[VZVirtualMachineView alloc] init];
	view.virtualMachine = saivz_vm;
	view.capturesSystemKeys = YES;

	win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 1280, 720)
					  styleMask:NSWindowStyleMaskTitled |
						    NSWindowStyleMaskClosable |
						    NSWindowStyleMaskResizable |
						    NSWindowStyleMaskMiniaturizable
					    backing:NSBackingStoreBuffered
					      defer:NO];
	win.title = dir.lastPathComponent;
	win.contentView = view;
	win.delegate = del;
	[win center];
	[win makeKeyAndOrderFront:nil];
	saivz_keep[0] = win;
	saivz_keep[1] = del;

	[app activateIgnoringOtherApps:YES];
	[app run];

	return 0;
}

static int
saivz_cmd_ipsw_url(void)
{
	[VZMacOSRestoreImage fetchLatestSupportedWithCompletionHandler:
	 ^(VZMacOSRestoreImage *img, NSError *e) {
		if (!img) {
			saivz_log("unable to find out: %s", saivz_err(e));
			exit(1);
		}
		printf("%s\n", img.URL.absoluteString.UTF8String);
		exit(0);
	}];

	dispatch_main();
}

/* a new, empty, sparse disk image */

static int
saivz_make_disk(NSString *dir, unsigned long long gb)
{
	const char *path = [dir stringByAppendingPathComponent:@"disk.img"].UTF8String;
	int fd;

	fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		  0600);
	if (fd < 0) {
		saivz_log("unable to create %s: %s", path, strerror(errno));
		return 1;
	}

	if (ftruncate(fd, (off_t)(gb * SAIVZ_GB))) {
		saivz_log("unable to size %s: %s", path, strerror(errno));
		close(fd);
		return 1;
	}

	close(fd);

	return 0;
}

static void
saivz_install(NSString *dir, NSURL *ipsw, VZMacOSRestoreImage *img,
	      unsigned long long disk_gb, unsigned long long cpus,
	      unsigned long long memory_mb)
{
	VZMacOSConfigurationRequirements *req = img.mostFeaturefulSupportedConfiguration;
	VZVirtualMachineConfiguration *cfg;
	dispatch_source_t timer;
	VZMacOSInstaller *installer;
	VZMacAuxiliaryStorage *aux;
	NSError *e = nil;
	NSData *d;

	if (!req || !req.hardwareModel.supported) {
		saivz_log("this Mac can't run %s in a VM", ipsw.path.UTF8String);
		exit(1);
	}

	if (cpus < req.minimumSupportedCPUCount)
		cpus = req.minimumSupportedCPUCount;
	if (memory_mb * SAIVZ_MB < req.minimumSupportedMemorySize)
		memory_mb = (req.minimumSupportedMemorySize + SAIVZ_MB - 1) /
			    SAIVZ_MB;

	if (mkdir(dir.UTF8String, 0700)) {
		saivz_log("unable to create %s: %s", dir.UTF8String,
			  strerror(errno));
		exit(1);
	}

	if (saivz_lock(dir) < 0 || saivz_make_disk(dir, disk_gb))
		exit(1);

	aux = [[VZMacAuxiliaryStorage alloc]
		initCreatingStorageAtURL:saivz_file(dir, @"aux.img")
			   hardwareModel:req.hardwareModel
				 options:0
				   error:&e];
	if (!aux) {
		saivz_log("unable to create aux.img: %s", saivz_err(e));
		exit(1);
	}

	d = [NSJSONSerialization dataWithJSONObject:@{
			@"cpus": @(cpus),
			@"memory_mb": @(memory_mb) }
					    options:NSJSONWritingPrettyPrinted
					      error:&e];
	if (!d ||
	    ![req.hardwareModel.dataRepresentation
		writeToURL:saivz_file(dir, @"hw-model") options:0 error:&e] ||
	    ![[[VZMacMachineIdentifier alloc] init].dataRepresentation
		writeToURL:saivz_file(dir, @"machine-id") options:0 error:&e] ||
	    ![d writeToURL:saivz_file(dir, @"config.json") options:0 error:&e]) {
		saivz_log("unable to write the VM's files: %s", saivz_err(e));
		exit(1);
	}

	cfg = saivz_config(dir, nil, NO);
	if (!cfg)
		exit(1);

	saivz_vm = [[VZVirtualMachine alloc] initWithConfiguration:cfg];
	installer = [[VZMacOSInstaller alloc] initWithVirtualMachine:saivz_vm
						     restoreImageURL:ipsw];
	saivz_keep[0] = installer;

	saivz_log("installing %s in %s, %llu GiB disk, %llu cpus, %llu MiB",
		  ipsw.path.UTF8String, dir.UTF8String, disk_gb, cpus,
		  memory_mb);

	timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
				       dispatch_get_main_queue());
	dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW,
						       10 * NSEC_PER_SEC),
				  10 * NSEC_PER_SEC, NSEC_PER_SEC);
	dispatch_source_set_event_handler(timer, ^{
		saivz_log("%d%% installed",
			  (int)(installer.progress.fractionCompleted * 100));
	});
	dispatch_resume(timer);
	saivz_keep[1] = timer;

	[installer installWithCompletionHandler:^(NSError *ie) {
		if (ie) {
			saivz_log("installing failed: %s", saivz_err(ie));
			exit(1);
		}
		saivz_log("installed: now \"sai-vz run %s\" to set it up",
			  dir.UTF8String);
		exit(0);
	}];
}

static int
saivz_cmd_install(int argc, const char **argv)
{
	unsigned long long disk_gb = 80, cpus = 4, memory_mb = 4096, *pv;
	NSString *dir;
	NSURL *ipsw;
	int n;

	if (argc < 4)
		return 2;

	dir = @(argv[2]);
	ipsw = [NSURL fileURLWithPath:@(argv[3])];

	for (n = 4; n + 1 < argc; n += 2) {
		if (!strcmp(argv[n], "--disk-gb"))
			pv = &disk_gb;
		else if (!strcmp(argv[n], "--cpus"))
			pv = &cpus;
		else if (!strcmp(argv[n], "--memory-mb"))
			pv = &memory_mb;
		else
			return 2;

		if (saivz_number(argv[n + 1], pv))
			return 2;
	}
	if (n != argc)
		return 2;

	[VZMacOSRestoreImage loadFileURL:ipsw completionHandler:
	 ^(VZMacOSRestoreImage *img, NSError *e) {
		if (!img) {
			saivz_log("unable to use %s: %s", argv[3], saivz_err(e));
			exit(1);
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			saivz_install(dir, ipsw, img, disk_gb, cpus, memory_mb);
		});
	}];

	dispatch_main();
}

static void
saivz_usage(void)
{
	fprintf(stderr,
		"usage:\n"
		"  sai-vz ipsw-url\n"
		"  sai-vz install <bundle> <ipsw> [--disk-gb n] [--cpus n] "
			"[--memory-mb n]\n"
		"  sai-vz run <bundle>\n"
		"  sai-vz boot <dir> --mac <mac> --lock-fd <n>\n");
}

int
main(int argc, const char **argv)
{
	int r = 2;

	@autoreleasepool {
		if (argc >= 2) {
			if (!strcmp(argv[1], "ipsw-url") && argc == 2)
				r = saivz_cmd_ipsw_url();
			else if (!strcmp(argv[1], "install"))
				r = saivz_cmd_install(argc, argv);
			else if (!strcmp(argv[1], "run"))
				r = saivz_cmd_run(argc, argv);
			else if (!strcmp(argv[1], "boot"))
				r = saivz_cmd_boot(argc, argv);
		}
	}

	if (r == 2)
		saivz_usage();

	return r;
}
