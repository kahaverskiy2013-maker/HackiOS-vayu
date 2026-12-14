#import <UIKit/UIKit.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>

static const char *const kConfigPath = "/var/mobile/Library/Preferences/vayu_haptic.conf";

static int
clamp_int(int v, int lo, int hi)
{
	return v < lo ? lo : (v > hi ? hi : v);
}

static int
mv_for_strength(int strength)
{
	if (strength <= 0) {
		return 0;
	}
	return 1160 + (2800 - 1160) * strength / 100;
}

static void
save_config(int strength, int tap_ms)
{
	mkdir("/var/mobile/Library/Preferences", 0755);
	FILE *f = fopen(kConfigPath, "w");
	if (f) {
		fprintf(f, "%d %d\n", clamp_int(strength, 0, 100), clamp_int(tap_ms, 20, 60));
		fclose(f);
	}
}

static void
restore_config(void)
{
	FILE *f = fopen(kConfigPath, "r");
	if (!f) {
		return;
	}
	int strength = 100, tap_ms = 35;
	if (fscanf(f, "%d %d", &strength, &tap_ms) >= 1) {
		strength = clamp_int(strength, 0, 100);
		sysctlbyname("kern.vayu_haptic_strength", NULL, NULL, &strength, sizeof(strength));
		tap_ms = clamp_int(tap_ms, 20, 60);
		sysctlbyname("kern.vayu_haptic_tap_ms", NULL, NULL, &tap_ms, sizeof(tap_ms));
	}
	fclose(f);
}

@interface HapticController : UITableViewController
@property(nonatomic) int strength;
@property(nonatomic) int tapMs;
@property(nonatomic, strong) UISlider *slider;
@property(nonatomic, strong) UILabel *sliderLabel;
@end

@implementation HapticController

+ (NSArray<NSNumber *> *)presets {
	return @[ @0, @25, @45, @65, @85, @100 ];
}

+ (NSArray<NSString *> *)presetTitles {
	return @[
		@"Выключена (0%)",
		@"Очень слабая (25%)",
		@"Слабая (45%)",
		@"Средняя (65%)",
		@"Сильная (85%)",
		@"Максимальная (100%)"
	];
}

+ (NSArray<NSNumber *> *)durations {
	return @[ @25, @35, @50 ];
}

+ (NSArray<NSString *> *)durationTitles {
	return @[ @"Короткий (25 мс)", @"Стандартный (35 мс)", @"Ощутимый (50 мс)" ];
}

- (void)readSysctls {
	int v = 100;
	size_t n = sizeof(v);
	if (sysctlbyname("kern.vayu_haptic_strength", &v, &n, NULL, 0) == 0) {
		self.strength = clamp_int(v, 0, 100);
	} else {
		self.strength = 100;
	}
	v = 35;
	n = sizeof(v);
	if (sysctlbyname("kern.vayu_haptic_tap_ms", &v, &n, NULL, 0) == 0) {
		self.tapMs = clamp_int(v, 20, 60);
	} else {
		self.tapMs = 35;
	}
}

- (void)refresh {
	[self readSysctls];
	[self.tableView reloadData];
}

- (void)viewDidLoad {
	[super viewDidLoad];
	self.title = @"Вибрация";
	[self refresh];
}

- (void)viewWillAppear:(BOOL)animated {
	[super viewWillAppear:animated];
	[self refresh];
}

- (void)showError {
	UIAlertController *a = [UIAlertController
	    alertControllerWithTitle:@"Настройка не применена"
	                     message:[NSString stringWithUTF8String:strerror(errno)]
	              preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)triggerTestPulse {
	int one = 1;
	sysctlbyname("kern.vayu_haptic_test", NULL, NULL, &one, sizeof(one));
}

- (void)applyStrength:(int)strength withTest:(BOOL)test {
	strength = clamp_int(strength, 0, 100);
	if (sysctlbyname("kern.vayu_haptic_strength", NULL, NULL, &strength, sizeof(strength)) != 0) {
		[self showError];
		return;
	}
	self.strength = strength;
	save_config(self.strength, self.tapMs);
	if (test && strength > 0) {
		[self triggerTestPulse];
	}
}

- (void)applyTapMs:(int)ms {
	ms = clamp_int(ms, 20, 60);
	if (sysctlbyname("kern.vayu_haptic_tap_ms", NULL, NULL, &ms, sizeof(ms)) != 0) {
		[self showError];
		return;
	}
	self.tapMs = ms;
	save_config(self.strength, self.tapMs);
	if (self.strength > 0) {
		[self triggerTestPulse];
	}
}

- (void)sliderChanged:(UISlider *)sender {
	int v = (int)(sender.value + 0.5f);
	if (v != self.strength) {
		[self applyStrength:v withTest:NO];
	}
	if (self.sliderLabel) {
		int mv = mv_for_strength(self.strength);
		self.sliderLabel.text = self.strength == 0
		    ? @"0% (выкл)"
		    : [NSString stringWithFormat:@"%d%% (%d мВ)", self.strength, mv];
	}
}

- (void)sliderReleased:(UISlider *)sender {
	int v = (int)(sender.value + 0.5f);
	[self applyStrength:v withTest:YES];
	[self.tableView reloadData];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)t {
	return 3;
}

- (NSInteger)tableView:(UITableView *)t numberOfRowsInSection:(NSInteger)s {
	if (s == 0) {
		return (NSInteger)[HapticController presets].count + 1;
	}
	if (s == 1) {
		return (NSInteger)[HapticController durations].count;
	}
	return 1;
}

- (NSString *)tableView:(UITableView *)t titleForHeaderInSection:(NSInteger)s {
	if (s == 0) {
		return @"Сила вибрации";
	}
	if (s == 1) {
		return @"Длительность отклика";
	}
	return @"Проверка";
}

- (NSString *)tableView:(UITableView *)t titleForFooterInSection:(NSInteger)s {
	if (s == 0) {
		return @"Точно настраивает напряжение вибромотора LRA (1160–2800 мВ). Сохраняется после перезагрузки.";
	}
	if (s == 2) {
		return @"Тестовый импульс воспроизводится с выбранной силой и длительностью.";
	}
	return nil;
}

- (UITableViewCell *)tableView:(UITableView *)t cellForRowAtIndexPath:(NSIndexPath *)p {
	if (p.section == 0 && p.row == (NSInteger)[HapticController presets].count) {
		UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
		c.selectionStyle = UITableViewCellSelectionStyleNone;

		UILabel *lbl = [[UILabel alloc] init];
		lbl.translatesAutoresizingMaskIntoConstraints = NO;
		lbl.font = [UIFont monospacedDigitSystemFontOfSize:14 weight:UIFontWeightMedium];
		int mv = mv_for_strength(self.strength);
		lbl.text = self.strength == 0
		    ? @"0% (выкл)"
		    : [NSString stringWithFormat:@"%d%% (%d мВ)", self.strength, mv];
		lbl.textColor = [UIColor secondaryLabelColor];
		[lbl setContentHuggingPriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];
		[lbl setContentCompressionResistancePriority:UILayoutPriorityRequired forAxis:UILayoutConstraintAxisHorizontal];

		UISlider *slider = [[UISlider alloc] init];
		slider.translatesAutoresizingMaskIntoConstraints = NO;
		slider.minimumValue = 0.0f;
		slider.maximumValue = 100.0f;
		slider.value = (float)self.strength;
		[slider addTarget:self action:@selector(sliderChanged:) forControlEvents:UIControlEventValueChanged];
		[slider addTarget:self action:@selector(sliderReleased:) forControlEvents:UIControlEventTouchUpInside | UIControlEventTouchUpOutside | UIControlEventTouchCancel];

		[c.contentView addSubview:slider];
		[c.contentView addSubview:lbl];
		[NSLayoutConstraint activateConstraints:@[
			[slider.leadingAnchor constraintEqualToAnchor:c.contentView.layoutMarginsGuide.leadingAnchor],
			[slider.centerYAnchor constraintEqualToAnchor:c.contentView.centerYAnchor],
			[slider.topAnchor constraintGreaterThanOrEqualToAnchor:c.contentView.topAnchor constant:8],
			[slider.bottomAnchor constraintLessThanOrEqualToAnchor:c.contentView.bottomAnchor constant:-8],
			[lbl.leadingAnchor constraintEqualToAnchor:slider.trailingAnchor constant:12],
			[lbl.trailingAnchor constraintEqualToAnchor:c.contentView.layoutMarginsGuide.trailingAnchor],
			[lbl.centerYAnchor constraintEqualToAnchor:c.contentView.centerYAnchor],
		]];
		self.slider = slider;
		self.sliderLabel = lbl;
		return c;
	}

	if (p.section == 0) {
		UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:nil];
		int preset = [HapticController presets][(NSUInteger)p.row].intValue;
		c.textLabel.text = [HapticController presetTitles][(NSUInteger)p.row];
		c.detailTextLabel.text = preset == 0 ? @"Выкл" : [NSString stringWithFormat:@"%d мВ", mv_for_strength(preset)];
		c.accessoryType = self.strength == preset ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
		return c;
	}

	if (p.section == 1) {
		UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
		int ms = [HapticController durations][(NSUInteger)p.row].intValue;
		c.textLabel.text = [HapticController durationTitles][(NSUInteger)p.row];
		c.accessoryType = self.tapMs == ms ? UITableViewCellAccessoryCheckmark : UITableViewCellAccessoryNone;
		return c;
	}

	UITableViewCell *c = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleDefault reuseIdentifier:nil];
	c.textLabel.text = @"Проверить вибрацию";
	c.textLabel.textColor = self.view.tintColor;
	c.textLabel.textAlignment = NSTextAlignmentCenter;
	return c;
}

- (void)tableView:(UITableView *)t didSelectRowAtIndexPath:(NSIndexPath *)p {
	[t deselectRowAtIndexPath:p animated:YES];
	if (p.section == 0) {
		if (p.row < (NSInteger)[HapticController presets].count) {
			int preset = [HapticController presets][(NSUInteger)p.row].intValue;
			[self applyStrength:preset withTest:YES];
			[self refresh];
		}
	} else if (p.section == 1) {
		int ms = [HapticController durations][(NSUInteger)p.row].intValue;
		[self applyTapMs:ms];
		[self refresh];
	} else if (p.section == 2) {
		[self triggerTestPulse];
	}
}

@end

@interface HapticApp : UIResponder <UIApplicationDelegate>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation HapticApp
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)opts {
	self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
	self.window.rootViewController = [[UINavigationController alloc]
	    initWithRootViewController:[[HapticController alloc] initWithStyle:UITableViewStyleInsetGrouped]];
	[self.window makeKeyAndVisible];
	return YES;
}
@end

int
main(int argc, char **argv)
{
	if (argc > 1 && strcmp(argv[1], "--restore") == 0) {
		restore_config();
		return 0;
	}
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass(HapticApp.class));
	}
}
