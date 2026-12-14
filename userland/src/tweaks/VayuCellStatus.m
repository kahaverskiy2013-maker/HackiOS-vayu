/*
 * VayuCellStatus.m: Lightweight SpringBoard cellular status bar & incoming-call banner
 * for HackiOS (vayu). Reads /dev/vayu-cell and /dev/vayu-voice directly.
 */
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define VAYU_CELL_MAGIC   0x43454c4cu
#define VAYU_CELL_VERSION 1

struct vayu_cell_record {
	uint32_t magic, version, size, seq;
	uint64_t updated_ms;
	uint32_t iccid_length, imsi_length;
	int32_t  signal_dbm, rsrq_db, snr_tenth_db;
	uint32_t lac, cid;
	uint16_t mcc, mnc;
	uint8_t  sim_state, card_state, app_state, pin_state, pin_retries;
	uint8_t  reg_state, radio, roam;
	uint32_t flags;
	char     operator_name[64];
	char     iccid_tail[8];
	char     imsi_tail[8];
	uint32_t reserved;
};

#define VAYU_VOICE_NUMBER_MAX 32
struct vayu_voice_status {
	uint32_t version, service_up, call_count;
	uint8_t  call_id, call_state, call_type, direction;
	uint16_t last_qmi_result, last_qmi_error;
	char     number[VAYU_VOICE_NUMBER_MAX];
};
struct vayu_voice_call_op { uint8_t call_id, reserved; uint16_t qmi_error; };
#define VAYU_VOICE_IOC_STATUS _IOR('V', 1, struct vayu_voice_status)
#define VAYU_VOICE_IOC_END    _IOWR('V', 3, struct vayu_voice_call_op)
#define VAYU_VOICE_IOC_ANSWER _IOWR('V', 4, struct vayu_voice_call_op)

@interface VayuCellOverlay : NSObject
@property (nonatomic, strong) UIWindow *statusWin;
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) UIWindow *callWin;
@property (nonatomic, strong) UILabel *callLabel;
@property (nonatomic, assign) uint8_t incomingCallId;
@end

@implementation VayuCellOverlay

+ (instancetype)shared {
	static VayuCellOverlay *inst;
	static dispatch_once_t once;
	dispatch_once(&once, ^{ inst = [[self alloc] init]; });
	return inst;
}

- (UIWindowScene *)activeScene {
	for (UIScene *s in [UIApplication sharedApplication].connectedScenes) {
		if ([s isKindOfClass:[UIWindowScene class]]) return (UIWindowScene *)s;
	}
	return nil;
}

- (void)setupUI {
	if (self.statusWin) return;
	UIWindowScene *scene = [self activeScene];
	CGRect sb = [UIScreen mainScreen].bounds;

	self.statusWin = scene ? [[UIWindow alloc] initWithWindowScene:scene]
	                       : [[UIWindow alloc] initWithFrame:CGRectMake(sb.size.width - 178, 12, 92, 20)];
	self.statusWin.frame = CGRectMake(sb.size.width - 178, 12, 92, 20);
	self.statusWin.windowLevel = UIWindowLevelStatusBar + 2;
	self.statusWin.backgroundColor = [UIColor clearColor];
	self.statusWin.userInteractionEnabled = NO;

	self.statusLabel = [[UILabel alloc] initWithFrame:self.statusWin.bounds];
	self.statusLabel.font = [UIFont systemFontOfSize:11 weight:UIFontWeightSemibold];
	self.statusLabel.textColor = [UIColor whiteColor];
	self.statusLabel.textAlignment = NSTextAlignmentRight;
	self.statusLabel.shadowColor = [UIColor colorWithWhite:0 alpha:0.6];
	self.statusLabel.shadowOffset = CGSizeMake(0, 0.5);
	self.statusLabel.text = @"";
	[self.statusWin addSubview:self.statusLabel];
	self.statusWin.hidden = NO;

	self.callWin = scene ? [[UIWindow alloc] initWithWindowScene:scene]
	                     : [[UIWindow alloc] initWithFrame:CGRectMake(16, 54, sb.size.width - 32, 66)];
	self.callWin.frame = CGRectMake(16, 54, sb.size.width - 32, 66);
	self.callWin.windowLevel = UIWindowLevelAlert + 5;
	self.callWin.backgroundColor = [UIColor colorWithRed:0.10 green:0.12 blue:0.14 alpha:0.94];
	self.callWin.layer.cornerRadius = 18;
	self.callWin.clipsToBounds = YES;
	self.callWin.hidden = YES;

	CGFloat cw = self.callWin.bounds.size.width;
	self.callLabel = [[UILabel alloc] initWithFrame:CGRectMake(14, 10, cw - 156, 46)];
	self.callLabel.font = [UIFont systemFontOfSize:14 weight:UIFontWeightSemibold];
	self.callLabel.textColor = [UIColor whiteColor];
	self.callLabel.numberOfLines = 2;
	[self.callWin addSubview:self.callLabel];

	UIButton *ans = [UIButton buttonWithType:UIButtonTypeSystem];
	ans.frame = CGRectMake(cw - 138, 15, 62, 36);
	ans.backgroundColor = [UIColor systemGreenColor];
	[ans setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	[ans setTitle:@"Отв." forState:UIControlStateNormal];
	ans.titleLabel.font = [UIFont boldSystemFontOfSize:13];
	ans.layer.cornerRadius = 10;
	[ans addTarget:self action:@selector(answerTapped) forControlEvents:UIControlEventTouchUpInside];
	[self.callWin addSubview:ans];

	UIButton *end = [UIButton buttonWithType:UIButtonTypeSystem];
	end.frame = CGRectMake(cw - 70, 15, 58, 36);
	end.backgroundColor = [UIColor systemRedColor];
	[end setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	[end setTitle:@"Сбр." forState:UIControlStateNormal];
	end.titleLabel.font = [UIFont boldSystemFontOfSize:13];
	end.layer.cornerRadius = 10;
	[end addTarget:self action:@selector(endTapped) forControlEvents:UIControlEventTouchUpInside];
	[self.callWin addSubview:end];
}

- (void)answerTapped {
	int fd = open("/dev/vayu-voice", O_RDWR);
	if (fd >= 0) {
		struct vayu_voice_call_op op = { .call_id = self.incomingCallId ? self.incomingCallId : 1 };
		(void)ioctl(fd, VAYU_VOICE_IOC_ANSWER, &op);
		close(fd);
	}
	self.callWin.hidden = YES;
}

- (void)endTapped {
	int fd = open("/dev/vayu-voice", O_RDWR);
	if (fd >= 0) {
		struct vayu_voice_call_op op = { .call_id = self.incomingCallId ? self.incomingCallId : 1 };
		(void)ioctl(fd, VAYU_VOICE_IOC_END, &op);
		close(fd);
	}
	self.callWin.hidden = YES;
}

- (void)poll {
	dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
		struct vayu_cell_record c;
		memset(&c, 0, sizeof(c));
		BOOL hasCell = NO;
		int fd = open("/dev/vayu-cell", O_RDONLY);
		if (fd >= 0) {
			hasCell = (read(fd, &c, sizeof(c)) == (ssize_t)sizeof(c) && c.magic == VAYU_CELL_MAGIC);
			close(fd);
		}
		struct vayu_voice_status v;
		memset(&v, 0, sizeof(v));
		BOOL hasVoice = NO;
		fd = open("/dev/vayu-voice", O_RDWR);
		if (fd >= 0) {
			hasVoice = (ioctl(fd, VAYU_VOICE_IOC_STATUS, &v) == 0);
			close(fd);
		}
		dispatch_async(dispatch_get_main_queue(), ^{
			[self setupUI];
			if (hasCell && c.reg_state == 1) {
				NSString *op = c.operator_name[0] ? [NSString stringWithUTF8String:c.operator_name] : @"LTE";
				NSString *tech = (c.radio == 8) ? @"LTE" : (c.radio == 0x0c ? @"5G" : @"3G");
				NSString *bars = (c.signal_dbm > -85) ? @"▂▄▆█" : (c.signal_dbm > -98 ? @"▂▄▆" : (c.signal_dbm > -110 ? @"▂▄" : @"▂"));
				self.statusLabel.text = [NSString stringWithFormat:@"%@ %@ %@", op, tech, bars];
			} else if (hasCell && c.sim_state == 4) {
				self.statusLabel.text = @"Поиск...";
			} else {
				self.statusLabel.text = @"";
			}

			if (hasVoice && v.call_state == 2) {
				self.incomingCallId = v.call_id ? v.call_id : 1;
				NSString *num = v.number[0] ? [NSString stringWithUTF8String:v.number] : @"Входящий";
				self.callLabel.text = [NSString stringWithFormat:@"Входящий вызов\n%@", num];
				self.callWin.hidden = NO;
			} else {
				self.callWin.hidden = YES;
			}
		});
	});
}

@end

__attribute__((constructor))
static void vayu_cell_sb_init(void) {
	NSString *bid = [NSBundle mainBundle].bundleIdentifier;
	if (![bid isEqualToString:@"com.apple.springboard"]) return;
	dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(8 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
		[[VayuCellOverlay shared] poll];
		[NSTimer scheduledTimerWithTimeInterval:4.0 target:[VayuCellOverlay shared] selector:@selector(poll) userInfo:nil repeats:YES];
	});
}
