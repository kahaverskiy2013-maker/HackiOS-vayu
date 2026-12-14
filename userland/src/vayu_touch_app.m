#import <UIKit/UIKit.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

static const char *const kConfigPath = "/var/mobile/Library/Preferences/vayu_touch.conf";

struct TouchModeOption {
	int code;
	const char *title;
	const char *detail;
};

static const struct TouchModeOption kModes[] = {
	{ 0,  "По умолчанию (как у автора)",        "Без преобразования координат" },
	{ 1,  "Нижняя половина перевёрнута (Y)",     "Верх норм, нижняя половина ↕ наоборот" },
	{ 2,  "Верхняя половина перевёрнута (Y)",    "Низ норм, верхняя половина ↕ наоборот" },
	{ 3,  "Правая половина перевёрнута (X)",     "Лево норм, правая половина ↔ наоборот" },
	{ 4,  "Левая половина перевёрнута (X)",      "Право норм, левая половина ↔ наоборот" },
	{ 5,  "Нижняя половина зеркально (X)",       "Верх норм, в нижней половине ↔ наоборот" },
	{ 6,  "Верхняя половина зеркально (X)",      "Низ норм, в верхней половине ↔ наоборот" },
	{ 7,  "Правая половина зеркально (Y)",       "Лево норм, в правой половине ↕ наоборот" },
	{ 8,  "Левая половина зеркально (Y)",        "Право норм, в левой половине ↕ наоборот" },
	{ 9,  "Верх и низ поменялись местами",       "Половины экрана сдвинуты по вертикали" },
	{ 10, "Лево и право поменялись местами",     "Половины экрана сдвинуты по горизонтали" },
	{ 11, "Весь экран перевёрнут по Y",          "Вертикальное зеркало (весь экран)" },
	{ 12, "Весь экран перевёрнут по X",          "Горизонтальное зеркало (весь экран)" },
	{ 13, "Весь экран на 180° (X и Y)",          "Полный переворот обеих осей" },
};

static void
save_mode(int mode)
{
	mkdir("/var/mobile/Library/Preferences", 0755);
	if (mode == 0) {
		remove(kConfigPath);
		return;
	}
	FILE *f = fopen(kConfigPath, "w");
	if (f) {
		fprintf(f, "%d\n", mode);
		fclose(f);
	}
}

@interface TouchTestView : UIView
@property(nonatomic) BOOL hasTouch;
@property(nonatomic) CGPoint touchPoint;
@property(nonatomic, strong) UILabel *coordsLabel;
@end

@implementation TouchTestView

- (instancetype)initWithFrame:(CGRect)frame {
	self = [super initWithFrame:frame];
	if (self) {
		self.backgroundColor = [UIColor secondarySystemGroupedBackgroundColor];
		self.clipsToBounds = YES;
		self.multipleTouchEnabled = NO;

		_coordsLabel = [[UILabel alloc] init];
		_coordsLabel.translatesAutoresizingMaskIntoConstraints = NO;
		_coordsLabel.font = [UIFont monospacedDigitSystemFontOfSize:13 weight:UIFontWeightMedium];
		_coordsLabel.textColor = [UIColor secondaryLabelColor];
		_coordsLabel.textAlignment = NSTextAlignmentCenter;
		_coordsLabel.text = @"Поводи пальцем здесь для проверки верхней и нижней половин";
		_coordsLabel.numberOfLines = 0;
		[self addSubview:_coordsLabel];

		[NSLayoutConstraint activateConstraints:@[
			[_coordsLabel.leadingAnchor constraintEqualToAnchor:self.leadingAnchor constant:12],
			[_coordsLabel.trailingAnchor constraintEqualToAnchor:self.trailingAnchor constant:-12],
			[_coordsLabel.bottomAnchor constraintEqualToAnchor:self.bottomAnchor constant:-10],
		]];
	}
	return self;
}

- (void)updateTouch:(NSSet<UITouch *> *)touches active:(BOOL)active {
	UITouch *t = [touches anyObject];
	if (!t) {
		return;
	}
	CGPoint pt = [t locationInView:self];
	self.hasTouch = active;
	self.touchPoint = pt;
	CGFloat w = MAX(self.bounds.size.width, 1.0);
	CGFloat h = MAX(self.bounds.size.height, 1.0);
	int px = (int)(pt.x / w * 100.0);
	int py = (int)(pt.y / h * 100.0);
	self.coordsLabel.text = active
	    ? [NSString stringWithFormat:@"Касание: X=%d%%  Y=%d%%", px, py]
	    : @"Отпущено — поводи ещё для проверки";
	[self setNeedsDisplay];
}

- (void)touchesBegan:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
	[self updateTouch:touches active:YES];
}

- (void)touchesMoved:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
	[self updateTouch:touches active:YES];
}

- (void)touchesEnded:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
	[self updateTouch:touches active:NO];
}

- (void)touchesCancelled:(NSSet<UITouch *> *)touches withEvent:(UIEvent *)event {
	[self updateTouch:touches active:NO];
}

- (void)drawRect:(CGRect)rect {
	CGContextRef ctx = UIGraphicsGetCurrentContext();
	if (!ctx) {
		return;
	}
	CGFloat w = rect.size.width, h = rect.size.height;
	CGContextSetStrokeColorWithColor(ctx, [[UIColor separatorColor] CGColor]);
	CGContextSetLineWidth(ctx, 1.0);
	CGFloat dash[] = { 4.0, 4.0 };
	CGContextSetLineDash(ctx, 0.0, dash, 2);
	CGContextMoveToPoint(ctx, 0, h * 0.5);
	CGContextAddLineToPoint(ctx, w, h * 0.5);
	CGContextMoveToPoint(ctx, w * 0.5, 0);
	CGContextAddLineToPoint(ctx, w * 0.5, h);
	CGContextStrokePath(ctx);

	if (self.hasTouch) {
		CGContextSetLineDash(ctx, 0.0, NULL, 0);
		CGContextSetFillColorWithColor(ctx, [self.tintColor CGColor]);
		CGFloat r = 16.0;
		CGContextFillEllipseInRect(ctx, CGRectMake(self.touchPoint.x - r, self.touchPoint.y - r, r * 2.0, r * 2.0));
	}
}

@end

@interface TouchController : UITableViewController
@property(nonatomic) int mode;
@property(nonatomic, strong) TouchTestView *testView;
@end

@implementation TouchController

- (void)refresh {
	int value = 0;
	size_t n = sizeof(value);
	self.mode = sysctlbyname("kern.vayu_touch_mode", &value, &n, NULL, 0) == 0 ? value : -1;
	[self.tableView reloadData];
}

- (void)resetMode {
	[self applyMode:0];
}

- (void)applyMode:(int)mode {
	if (sysctlbyname("kern.vayu_touch_mode", NULL, NULL, &mode, sizeof(mode)) != 0) {
		UIAlertController *a = [UIAlertController
		    alertControllerWithTitle:@"Ядро не поддерживает настройку"
		                     message:[NSString stringWithFormat:@"sysctl kern.vayu_touch_mode: %s\nОбновите boot.img на сборку с поддержкой фикса тача.", strerror(errno)]
		              preferredStyle:UIAlertControllerStyleAlert];
		[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
		[self presentViewController:a animated:YES completion:nil];
		return;
	}
	save_mode(mode);
	[self refresh];
}

- (void)viewDidLoad {
	[super viewDidLoad];
	self.title = @"Тачскрин Vayu";
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc]
	    initWithTitle:@"Сброс (0)"
	            style:UIBarButtonItemStylePlain
	           target:self
	           action:@selector(resetMode)];
	self.testView = [[TouchTestView alloc] initWithFrame:CGRectMake(0, 0, 320, 170)];
	[self refresh];
}

- (void)viewWillAppear:(BOOL)animated {
	[super viewWillAppear:animated];
	[self refresh];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)t {
	return 2;
}

- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s {
	if (s == 0) {
		return 1;
	}
	return (NSInteger)(sizeof(kModes) / sizeof(kModes[0]));
}

- (NSString *)tableView:(UITableView *)t titleForHeaderInSection:(NSInteger)s {
	return s == 0 ? @"Проверка касания" : @"Режим координат тача";
}

- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s {
	if (s == 0) {
		return @"Точка должна двигаться точно под пальцем во всех четырёх четвертях.";
	}
	return @"По умолчанию выбран режим 0 (как у автора). Выбор сохраняется в /var/mobile/Library/Preferences/vayu_touch.conf и применяется после перезагрузки.";
}

- (CGFloat)tableView:(UITableView *)t heightForRowAtIndexPath:(NSIndexPath *)p {
	if (p.section == 0) {
		return 170.0;
	}
	return UITableViewAutomaticDimension;
}

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p {
	if (p.section == 0) {
		UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
		c.selectionStyle = UITableViewCellSelectionStyleNone;
		self.testView.translatesAutoresizingMaskIntoConstraints = NO;
		[c.contentView addSubview:self.testView];
		[NSLayoutConstraint activateConstraints:@[
			[self.testView.topAnchor constraintEqualToAnchor:c.contentView.topAnchor],
			[self.testView.bottomAnchor constraintEqualToAnchor:c.contentView.bottomAnchor],
			[self.testView.leadingAnchor constraintEqualToAnchor:c.contentView.leadingAnchor],
			[self.testView.trailingAnchor constraintEqualToAnchor:c.contentView.trailingAnchor],
		]];
		return c;
	}
	const struct TouchModeOption *opt = &kModes[(NSUInteger)p.row];
	UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
	c.textLabel.text = [NSString stringWithFormat:@"%d. %@", opt->code, [NSString stringWithUTF8String:opt->title]];
	c.textLabel.numberOfLines = 0;
	c.detailTextLabel.text = [NSString stringWithUTF8String:opt->detail];
	c.detailTextLabel.numberOfLines = 0;
	c.accessoryType = self.mode == opt->code ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
	return c;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p {
	[t deselectRowAtIndexPath:p animated:YES];
	if (p.section == 1) {
		int code = kModes[(NSUInteger)p.row].code;
		[self applyMode:code];
	}
}

@end

@interface TouchApp : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation TouchApp
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
	self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
	self.window.rootViewController = [[UINavigationController alloc]
	    initWithRootViewController:[[TouchController alloc] initWithStyle:UITableViewStyleInsetGrouped]];
	[self.window makeKeyAndVisible];
	return YES;
}
@end

int
main(int argc, char **argv)
{
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass(TouchApp.class));
	}
}
