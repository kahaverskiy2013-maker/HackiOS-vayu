#import <UIKit/UIKit.h>
#import <CoreImage/CoreImage.h>
#import <objc/runtime.h>
#import <objc/message.h>
#import <dlfcn.h>
#import <stdio.h>

@interface RedwoodDocPickerVC : UITableViewController
@property (nonatomic, weak) UIDocumentPickerViewController *originalPicker;
@property (nonatomic, copy) NSString *directoryPath;
@property (nonatomic, strong) NSArray<NSURL *> *exportURLs;
@property (nonatomic, assign) BOOL moveOnExport;
@property (nonatomic, strong) NSMutableArray<NSString *> *dirs;
@property (nonatomic, strong) NSMutableArray<NSString *> *files;
@end

@implementation RedwoodDocPickerVC

- (instancetype)initWithPicker:(UIDocumentPickerViewController *)picker
                          path:(NSString *)path
                    exportURLs:(NSArray<NSURL *> *)exportURLs
                  moveOnExport:(BOOL)moveOnExport
{
	if ((self = [super initWithStyle:UITableViewStyleInsetGrouped])) {
		_originalPicker = picker;
		_directoryPath = [path copy];
		_exportURLs = exportURLs;
		_moveOnExport = moveOnExport;
	}
	return self;
}

- (void)viewDidLoad
{
	[super viewDidLoad];
	self.title = [self.directoryPath isEqualToString:@"/"] ? @"/" : [self.directoryPath lastPathComponent];
	if (self.exportURLs.count > 0) {
		UIBarButtonItem *saveBtn = [[UIBarButtonItem alloc]
		    initWithTitle:@"Save"
		            style:UIBarButtonItemStyleDone
		           target:self
		           action:@selector(saveHereTapped)];
		UIBarButtonItem *cancelBtn = [[UIBarButtonItem alloc]
		    initWithBarButtonSystemItem:UIBarButtonSystemItemCancel
		                         target:self
		                         action:@selector(cancelTapped)];
		self.navigationItem.rightBarButtonItems = @[saveBtn, cancelBtn];
	} else {
		self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
		    initWithBarButtonSystemItem:UIBarButtonSystemItemCancel
		                         target:self
		                         action:@selector(cancelTapped)];
	}
	[self updateLeftButtons];
	[self reloadDirectory];
}

- (void)updateLeftButtons
{
	UIBarButtonItem *dlBtn = [[UIBarButtonItem alloc]
	    initWithTitle:@"Downloads"
	            style:UIBarButtonItemStylePlain
	           target:self
	           action:@selector(goDownloads)];
	UIBarButtonItem *upBtn = [[UIBarButtonItem alloc]
	    initWithTitle:@"Up"
	            style:UIBarButtonItemStylePlain
	           target:self
	           action:@selector(goUp)];
	if ([self.directoryPath isEqualToString:@"/"]) {
		self.navigationItem.leftBarButtonItems = @[dlBtn];
	} else {
		self.navigationItem.leftBarButtonItems = @[upBtn, dlBtn];
	}
}

- (void)reloadDirectory
{
	self.dirs = [NSMutableArray array];
	self.files = [NSMutableArray array];
	NSFileManager *fm = [NSFileManager defaultManager];
	NSArray<NSString *> *items = [fm contentsOfDirectoryAtPath:self.directoryPath error:nil];
	for (NSString *name in items) {
		if ([name hasPrefix:@"."]) {
			continue;
		}
		NSString *full = [self.directoryPath stringByAppendingPathComponent:name];
		BOOL isDir = NO;
		if ([fm fileExistsAtPath:full isDirectory:&isDir] && isDir) {
			[self.dirs addObject:name];
		} else {
			[self.files addObject:name];
		}
	}
	[self.dirs sortUsingSelector:@selector(localizedCaseInsensitiveCompare:)];
	[self.files sortUsingSelector:@selector(localizedCaseInsensitiveCompare:)];
	[self.tableView reloadData];
}

- (void)saveHereTapped
{
	NSFileManager *fm = [NSFileManager defaultManager];
	[fm createDirectoryAtPath:self.directoryPath withIntermediateDirectories:YES attributes:nil error:nil];
	NSMutableArray<NSURL *> *saved = [NSMutableArray array];
	for (NSURL *src in self.exportURLs) {
		BOOL scoped = [src startAccessingSecurityScopedResource];
		NSString *name = [src lastPathComponent];
		if (name.length == 0) {
			name = @"file";
		}
		NSString *dstPath = [self.directoryPath stringByAppendingPathComponent:name];
		NSURL *dst = [NSURL fileURLWithPath:dstPath];
		if ([fm fileExistsAtPath:dstPath]) {
			[fm removeItemAtPath:dstPath error:nil];
		}
		NSError *err = nil;
		BOOL ok = self.moveOnExport
		    ? [fm moveItemAtURL:src toURL:dst error:&err]
		    : [fm copyItemAtURL:src toURL:dst error:&err];
		if (scoped) {
			[src stopAccessingSecurityScopedResource];
		}
		if (ok) {
			[saved addObject:dst];
		} else {
			fprintf(stderr, "redwood-docpicker: save failed %s -> %s: %s\n",
			    src.path.UTF8String ?: "", dstPath.UTF8String ?: "",
			    err.localizedDescription.UTF8String ?: "unknown");
		}
	}
	UIDocumentPickerViewController *picker = self.originalPicker;
	id<UIDocumentPickerDelegate> delegate = picker.delegate;
	[picker dismissViewControllerAnimated:YES completion:^{
		if (!delegate) {
			return;
		}
		if (saved.count > 0) {
			if ([delegate respondsToSelector:@selector(documentPicker:didPickDocumentsAtURLs:)]) {
				[delegate documentPicker:picker didPickDocumentsAtURLs:saved];
			} else if ([delegate respondsToSelector:@selector(documentPicker:didPickDocumentAtURL:)]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
				[delegate documentPicker:picker didPickDocumentAtURL:saved.firstObject];
#pragma clang diagnostic pop
			}
		} else if ([delegate respondsToSelector:@selector(documentPickerWasCancelled:)]) {
			[delegate documentPickerWasCancelled:picker];
		}
	}];
}

- (void)cancelTapped
{
	UIDocumentPickerViewController *picker = self.originalPicker;
	id<UIDocumentPickerDelegate> delegate = picker.delegate;
	[picker dismissViewControllerAnimated:YES completion:^{
		if (delegate && [delegate respondsToSelector:@selector(documentPickerWasCancelled:)]) {
			[delegate documentPickerWasCancelled:picker];
		}
	}];
}

- (void)goUp
{
	NSString *parent = [self.directoryPath stringByDeletingLastPathComponent];
	if (parent.length == 0) {
		parent = @"/";
	}
	self.directoryPath = parent;
	self.title = [parent isEqualToString:@"/"] ? @"/" : [parent lastPathComponent];
	[self updateLeftButtons];
	[self reloadDirectory];
}

- (void)goDownloads
{
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *dl = @"/var/mobile/Downloads";
	[fm createDirectoryAtPath:dl withIntermediateDirectories:YES attributes:nil error:nil];
	self.directoryPath = dl;
	self.title = @"Downloads";
	[self updateLeftButtons];
	[self reloadDirectory];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tableView
{
	return 2;
}

- (NSInteger)tableView:(UITableView *)tableView numberOfRowsInSection:(NSInteger)section
{
	return section == 0 ? (NSInteger)self.dirs.count : (NSInteger)self.files.count;
}

- (NSString *)tableView:(UITableView *)tableView titleForHeaderInSection:(NSInteger)section
{
	if (section == 0) {
		if (self.exportURLs.count > 0) {
			NSString *first = [self.exportURLs.firstObject lastPathComponent] ?: @"file";
			return [NSString stringWithFormat:@"Save \"%@\" to: %@", first, self.directoryPath];
		}
		return self.dirs.count ? @"Folders" : nil;
	}
	return self.files.count ? self.directoryPath : @"No files";
}

- (UITableViewCell *)tableView:(UITableView *)tableView cellForRowAtIndexPath:(NSIndexPath *)indexPath
{
	UITableViewCell *cell = [tableView dequeueReusableCellWithIdentifier:@"rwfile"];
	if (!cell) {
		cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"rwfile"];
	}
	if (indexPath.section == 0) {
		NSString *name = self.dirs[(NSUInteger)indexPath.row];
		cell.textLabel.text = name;
		cell.detailTextLabel.text = @"Folder";
		cell.imageView.image = [UIImage systemImageNamed:@"folder.fill"];
		cell.accessoryType = UITableViewCellAccessoryDisclosureIndicator;
	} else {
		NSString *name = self.files[(NSUInteger)indexPath.row];
		NSString *full = [self.directoryPath stringByAppendingPathComponent:name];
		NSDictionary *attrs = [[NSFileManager defaultManager] attributesOfItemAtPath:full error:nil];
		unsigned long long sz = [attrs fileSize];
		NSString *szStr = sz >= (1024ULL * 1024ULL)
		    ? [NSString stringWithFormat:@"%.1f MB", (double)sz / (1024.0 * 1024.0)]
		    : [NSString stringWithFormat:@"%llu KB", (sz + 1023ULL) / 1024ULL];
		cell.textLabel.text = name;
		cell.detailTextLabel.text = szStr;
		cell.imageView.image = [UIImage systemImageNamed:@"doc.fill"];
		cell.accessoryType = UITableViewCellAccessoryNone;
	}
	return cell;
}

- (void)tableView:(UITableView *)tableView didSelectRowAtIndexPath:(NSIndexPath *)indexPath
{
	[tableView deselectRowAtIndexPath:indexPath animated:YES];
	if (indexPath.section == 0) {
		NSString *name = self.dirs[(NSUInteger)indexPath.row];
		NSString *next = [self.directoryPath stringByAppendingPathComponent:name];
		RedwoodDocPickerVC *sub = [[RedwoodDocPickerVC alloc] initWithPicker:self.originalPicker
		                                                                path:next
		                                                          exportURLs:self.exportURLs
		                                                        moveOnExport:self.moveOnExport];
		[self.navigationController pushViewController:sub animated:YES];
		return;
	}
	if (self.exportURLs.count > 0) {
		return;
	}
	NSString *name = self.files[(NSUInteger)indexPath.row];
	NSString *full = [self.directoryPath stringByAppendingPathComponent:name];
	NSURL *url = [NSURL fileURLWithPath:full];
	UIDocumentPickerViewController *picker = self.originalPicker;
	id<UIDocumentPickerDelegate> delegate = picker.delegate;
	[picker dismissViewControllerAnimated:YES completion:^{
		if (!delegate) {
			return;
		}
		if ([delegate respondsToSelector:@selector(documentPicker:didPickDocumentsAtURLs:)]) {
			[delegate documentPicker:picker didPickDocumentsAtURLs:@[url]];
		} else if ([delegate respondsToSelector:@selector(documentPicker:didPickDocumentAtURL:)]) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
			[delegate documentPicker:picker didPickDocumentAtURL:url];
#pragma clang diagnostic pop
		}
	}];
}

@end

static const void *kRedwoodNavKey = &kRedwoodNavKey;
static const void *kRedwoodCustomKey = &kRedwoodCustomKey;
static const void *kRedwoodExportURLsKey = &kRedwoodExportURLsKey;
static const void *kRedwoodMoveKey = &kRedwoodMoveKey;
static BOOL gInstalled = NO;

static id
rw_super_init(id self)
{
	struct objc_super sup = { self, [UIViewController class] };
	return ((id (*)(struct objc_super *, SEL, id, id))objc_msgSendSuper)(
	    &sup, @selector(initWithNibName:bundle:), nil, nil);
}

static id
hooked_init_open_copy(id self, SEL _cmd, id types, BOOL asCopy)
{
	(void)_cmd; (void)types; (void)asCopy;
	self = rw_super_init(self);
	if (self) {
		objc_setAssociatedObject(self, kRedwoodCustomKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return self;
}

static id
hooked_init_open(id self, SEL _cmd, id types)
{
	return hooked_init_open_copy(self, _cmd, types, YES);
}

static id
hooked_init_open_files(id self, SEL _cmd, id types)
{
	return hooked_init_open_copy(self, _cmd, types, YES);
}

static id
hooked_init_doc_types(id self, SEL _cmd, id types, NSUInteger mode)
{
	(void)mode;
	return hooked_init_open_copy(self, _cmd, types, mode == 0);
}

static id
hooked_init_export_urls_copy(id self, SEL _cmd, NSArray<NSURL *> *urls, BOOL asCopy)
{
	(void)_cmd;
	fprintf(stderr, "redwood-docpicker: initForExportingURLs count=%lu asCopy=%d\n",
	    (unsigned long)urls.count, asCopy);
	self = rw_super_init(self);
	if (self) {
		objc_setAssociatedObject(self, kRedwoodCustomKey, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		objc_setAssociatedObject(self, kRedwoodExportURLsKey, urls, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		objc_setAssociatedObject(self, kRedwoodMoveKey, @(!asCopy), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
	}
	return self;
}

static id
hooked_init_export_urls(id self, SEL _cmd, NSArray<NSURL *> *urls)
{
	return hooked_init_export_urls_copy(self, _cmd, urls, NO);
}

static id
hooked_init_urls_mode(id self, SEL _cmd, NSArray<NSURL *> *urls, NSUInteger mode)
{
	return hooked_init_export_urls_copy(self, _cmd, urls, mode == 2);
}

static id
hooked_init_url_mode(id self, SEL _cmd, NSURL *url, NSUInteger mode)
{
	NSArray *urls = url ? @[url] : @[];
	return hooked_init_export_urls_copy(self, _cmd, urls, mode == 2);
}

static void (*orig_dp_view_did_load)(id, SEL);
static void
hooked_dp_view_did_load(id self, SEL _cmd)
{
	if (![objc_getAssociatedObject(self, kRedwoodCustomKey) boolValue]) {
		if (orig_dp_view_did_load) {
			orig_dp_view_did_load(self, _cmd);
		}
		return;
	}
	struct objc_super sup = { self, [UIViewController class] };
	((void (*)(struct objc_super *, SEL))objc_msgSendSuper)(&sup, @selector(viewDidLoad));

	UIViewController *vc = (UIViewController *)self;
	if (objc_getAssociatedObject(self, kRedwoodNavKey) != nil) {
		return;
	}
	NSFileManager *fm = [NSFileManager defaultManager];
	NSString *dl = @"/var/mobile/Downloads";
	[fm createDirectoryAtPath:dl withIntermediateDirectories:YES attributes:nil error:nil];
	NSArray<NSURL *> *exportURLs = objc_getAssociatedObject(self, kRedwoodExportURLsKey);
	BOOL moveOnExport = [objc_getAssociatedObject(self, kRedwoodMoveKey) boolValue];
	RedwoodDocPickerVC *browser = [[RedwoodDocPickerVC alloc] initWithPicker:(UIDocumentPickerViewController *)self
	                                                                    path:dl
	                                                              exportURLs:exportURLs
	                                                            moveOnExport:moveOnExport];
	UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:browser];
	objc_setAssociatedObject(self, kRedwoodNavKey, nav, OBJC_ASSOCIATION_RETAIN_NONATOMIC);

	[vc addChildViewController:nav];
	nav.view.frame = vc.view.bounds;
	nav.view.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	[vc.view addSubview:nav.view];
	[nav didMoveToParentViewController:vc];
}

static void (*orig_present_vc)(id, SEL, UIViewController *, BOOL, void (^)(void));
static void
hooked_present_vc(id self, SEL _cmd, UIViewController *vc, BOOL animated, void (^completion)(void))
{
	if (vc != nil && [vc isKindOfClass:[UIDocumentPickerViewController class]] &&
	    ![objc_getAssociatedObject(vc, kRedwoodCustomKey) boolValue]) {
		UIDocumentPickerViewController *picker = (UIDocumentPickerViewController *)vc;
		NSFileManager *fm = [NSFileManager defaultManager];
		NSString *dl = @"/var/mobile/Downloads";
		[fm createDirectoryAtPath:dl withIntermediateDirectories:YES attributes:nil error:nil];
		RedwoodDocPickerVC *browser = [[RedwoodDocPickerVC alloc] initWithPicker:picker
		                                                                    path:dl
		                                                              exportURLs:nil
		                                                            moveOnExport:NO];
		UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:browser];
		orig_present_vc(self, _cmd, nav, animated, completion);
		return;
	}
	orig_present_vc(self, _cmd, vc, animated, completion);
}

static void
swizzle_or_add(Class cls, SEL sel, IMP imp, const char *types, IMP *origOut)
{
	Method m = class_getInstanceMethod(cls, sel);
	if (m != NULL) {
		IMP prev = method_setImplementation(m, imp);
		if (origOut) {
			*origOut = prev;
		}
	} else if (types != NULL) {
		class_addMethod(cls, sel, imp, types);
	}
}

static id (*orig_ci_ctx_opts)(id, SEL, NSDictionary *);
static id
hooked_ci_ctx_opts(id self, SEL _cmd, NSDictionary *options)
{
	NSMutableDictionary *opts = options ? [options mutableCopy] : [NSMutableDictionary dictionary];
	if (opts[kCIContextUseSoftwareRenderer] == nil) {
		opts[kCIContextUseSoftwareRenderer] = @YES;
	}
	return orig_ci_ctx_opts(self, _cmd, opts);
}

static id (*orig_ci_ctx)(id, SEL);
static id
hooked_ci_ctx(id self, SEL _cmd)
{
	(void)_cmd;
	return [self contextWithOptions:@{ kCIContextUseSoftwareRenderer: @YES }];
}

static id (*orig_ci_init_opts)(id, SEL, NSDictionary *);
static id
hooked_ci_init_opts(id self, SEL _cmd, NSDictionary *options)
{
	NSMutableDictionary *opts = options ? [options mutableCopy] : [NSMutableDictionary dictionary];
	if (opts[kCIContextUseSoftwareRenderer] == nil) {
		opts[kCIContextUseSoftwareRenderer] = @YES;
	}
	return orig_ci_init_opts(self, _cmd, opts);
}

static id (*orig_ci_init)(id, SEL);
static id
hooked_ci_init(id self, SEL _cmd)
{
	(void)_cmd;
	return [(CIContext *)self initWithOptions:@{ kCIContextUseSoftwareRenderer: @YES }];
}

static void
install_coreimage_fallback(void)
{
	static BOOL ciInstalled = NO;
	if (ciInstalled) {
		return;
	}
	id (*mtl_create)(void) = (id (*)(void))dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
	if (mtl_create != NULL && mtl_create() != nil) {
		return;
	}
	Class ciClass = objc_getClass("CIContext");
	if (ciClass == Nil) {
		return;
	}
	ciInstalled = YES;
	Class meta = object_getClass(ciClass);
	swizzle_or_add(meta, @selector(contextWithOptions:),
	    (IMP)hooked_ci_ctx_opts, "@@:@", (IMP *)&orig_ci_ctx_opts);
	swizzle_or_add(meta, @selector(context),
	    (IMP)hooked_ci_ctx, "@@:", (IMP *)&orig_ci_ctx);
	swizzle_or_add(ciClass, @selector(initWithOptions:),
	    (IMP)hooked_ci_init_opts, "@@:@", (IMP *)&orig_ci_init_opts);
	swizzle_or_add(ciClass, @selector(init),
	    (IMP)hooked_ci_init, "@@:", (IMP *)&orig_ci_init);
}

static void
install_now(void)
{
	install_coreimage_fallback();
	if (gInstalled) {
		return;
	}
	Class dpClass = objc_getClass("UIDocumentPickerViewController");
	if (dpClass == Nil) {
		return;
	}
	gInstalled = YES;
	swizzle_or_add(dpClass, @selector(initForOpeningContentTypes:asCopy:),
	    (IMP)hooked_init_open_copy, "@@:@B", NULL);
	swizzle_or_add(dpClass, @selector(initForOpeningContentTypes:),
	    (IMP)hooked_init_open, "@@:@", NULL);
	swizzle_or_add(dpClass, sel_registerName("initForOpeningFilesWithContentTypes:"),
	    (IMP)hooked_init_open_files, "@@:@", NULL);
	swizzle_or_add(dpClass, @selector(initWithDocumentTypes:inMode:),
	    (IMP)hooked_init_doc_types, "@@:@Q", NULL);
	swizzle_or_add(dpClass, @selector(initForExportingURLs:asCopy:),
	    (IMP)hooked_init_export_urls_copy, "@@:@B", NULL);
	swizzle_or_add(dpClass, @selector(initForExportingURLs:),
	    (IMP)hooked_init_export_urls, "@@:@", NULL);
	swizzle_or_add(dpClass, @selector(initWithURLs:inMode:),
	    (IMP)hooked_init_urls_mode, "@@:@Q", NULL);
	swizzle_or_add(dpClass, @selector(initWithURL:inMode:),
	    (IMP)hooked_init_url_mode, "@@:@Q", NULL);
	swizzle_or_add(dpClass, @selector(viewDidLoad),
	    (IMP)hooked_dp_view_did_load, "v@:", (IMP *)&orig_dp_view_did_load);
	Class vcClass = objc_getClass("UIViewController");
	if (vcClass != Nil) {
		swizzle_or_add(vcClass, @selector(presentViewController:animated:completion:),
		    (IMP)hooked_present_vc, "v@:@B@?", (IMP *)&orig_present_vc);
	}
}

void
redwood_install_docpicker_hook(void)
{
	install_now();
	dispatch_async(dispatch_get_main_queue(), ^{
		install_now();
	});
}
