/*
 * vayu_phone_app.m: Native iOS 16.5 UIKit Phone / SMS / Cellular app for HackiOS (vayu).
 *
 * Talks directly to kernel devices:
 *   /dev/vayu-voice  (QMI Voice 0x09 + APR MVM/CVP voice audio)
 *   /dev/vayu-sms    (QMI WMS 0x05 inbox, send, delete, refresh)
 *   /dev/vayu-cell   (QMI UIM/NAS/DMS SIM & network telemetry)
 */
#import <UIKit/UIKit.h>
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <arpa/inet.h>
#include <net/if.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* ---- /dev/vayu-voice ABI ---- */
#define VAYU_VOICE_NUMBER_MAX       32
#define VAYU_VOICE_CALL_VOICE       0x00
#define VAYU_VOICE_CALL_EMERGENCY   0x09

struct vayu_voice_status {
	uint32_t version;
	uint32_t service_up;
	uint32_t call_count;
	uint8_t  call_id;
	uint8_t  call_state;
	uint8_t  call_type;
	uint8_t  direction;
	uint16_t last_qmi_result;
	uint16_t last_qmi_error;
	char     number[VAYU_VOICE_NUMBER_MAX];
};

struct vayu_voice_dial {
	char     number[VAYU_VOICE_NUMBER_MAX];
	uint8_t  call_type;
	uint8_t  call_id;
	uint16_t qmi_error;
};

struct vayu_voice_call_op {
	uint8_t  call_id;
	uint8_t  reserved;
	uint16_t qmi_error;
};

#define VAYU_VOICE_IOC_STATUS   _IOR('V', 1, struct vayu_voice_status)
#define VAYU_VOICE_IOC_DIAL     _IOWR('V', 2, struct vayu_voice_dial)
#define VAYU_VOICE_IOC_END      _IOWR('V', 3, struct vayu_voice_call_op)
#define VAYU_VOICE_IOC_ANSWER   _IOWR('V', 4, struct vayu_voice_call_op)
#define VAYU_VOICE_IOC_REFRESH  _IO('V', 5)

/* ---- /dev/vayu-cell ABI ---- */
#define VAYU_CELL_MAGIC          0x43454c4cu
#define VAYU_CELL_VERSION        1

struct vayu_cell_record {
	uint32_t magic;
	uint32_t version;
	uint32_t size;
	uint32_t seq;
	uint64_t updated_ms;
	uint32_t iccid_length;
	uint32_t imsi_length;
	int32_t  signal_dbm;
	int32_t  rsrq_db;
	int32_t  snr_tenth_db;
	uint32_t lac;
	uint32_t cid;
	uint16_t mcc;
	uint16_t mnc;
	uint8_t  sim_state;
	uint8_t  card_state;
	uint8_t  app_state;
	uint8_t  pin_state;
	uint8_t  pin_retries;
	uint8_t  reg_state;
	uint8_t  radio;
	uint8_t  roam;
	uint32_t flags;
	char     operator_name[64];
	char     iccid_tail[8];
	char     imsi_tail[8];
	uint32_t reserved;
};

/* ---- /dev/vayu-sms ABI ---- */
#define VAYU_SMS_NUMBER_MAX     32
#define VAYU_SMS_TEXT_MAX       640
#define VAYU_SMS_TIMESTAMP_MAX  26
#define VAYU_SMS_INBOX          16

struct vayu_sms_message {
	uint32_t seq;
	uint32_t storage;
	uint32_t index;
	uint32_t tag;
	uint32_t flags;
	uint32_t alphabet;
	uint32_t text_length;
	uint32_t number_length;
	uint64_t received_ms;
	char     timestamp[VAYU_SMS_TIMESTAMP_MAX];
	char     number[VAYU_SMS_NUMBER_MAX];
	char     text[VAYU_SMS_TEXT_MAX];
};

struct vayu_sms_count {
	uint32_t count;
	uint32_t capacity;
	uint32_t unread;
	uint32_t next_seq;
};

struct vayu_sms_get {
	uint32_t seq;
	struct vayu_sms_message message;
};

struct vayu_sms_send {
	char     number[VAYU_SMS_NUMBER_MAX];
	uint32_t text_length;
	uint32_t message_id;
	uint32_t message_reference;
	uint32_t pdu_length;
	char     text[VAYU_SMS_TEXT_MAX];
};

struct vayu_sms_delete {
	uint32_t seq;
};

struct vayu_sms_status {
	uint32_t magic;
	uint32_t version;
	uint32_t size;
	uint32_t state;
	uint32_t wms_present;
	uint32_t event_report;
	uint32_t routes_known;
	uint32_t routes_written;
	uint32_t routes_allowed;
	uint32_t route_count;
	uint32_t store;
	uint32_t inbox_count;
	uint32_t received;
	uint32_t sent;
	uint32_t deleted;
	uint32_t dropped;
	uint32_t requests;
	uint32_t failures;
	uint32_t last_result;
	uint32_t last_error;
	uint32_t last_message;
	uint32_t last_gsm_cause;
	uint32_t last_failure;
};

#define VAYU_SMS_IOC_NUMBER(group, number, type) \
	((uint32_t)0xc0000000u | (((uint32_t)sizeof(type) & 0x1fffu) << 16) | \
	 ((uint32_t)(group) << 8) | (uint32_t)(number))
#define VAYU_SMS_IOC_COUNT     VAYU_SMS_IOC_NUMBER('S', 1, struct vayu_sms_count)
#define VAYU_SMS_IOC_GET       VAYU_SMS_IOC_NUMBER('S', 2, struct vayu_sms_get)
#define VAYU_SMS_IOC_SEND      VAYU_SMS_IOC_NUMBER('S', 3, struct vayu_sms_send)
#define VAYU_SMS_IOC_DELETE    VAYU_SMS_IOC_NUMBER('S', 4, struct vayu_sms_delete)
#define VAYU_SMS_IOC_STATUS    VAYU_SMS_IOC_NUMBER('S', 5, struct vayu_sms_status)
#define VAYU_SMS_IOC_REFRESH   VAYU_SMS_IOC_NUMBER('S', 6, uint32_t)

/* ---- Helpers ---- */
static BOOL read_cell_record(struct vayu_cell_record *out) {
	memset(out, 0, sizeof(*out));
	int fd = open("/dev/vayu-cell", O_RDONLY);
	if (fd < 0) return NO;
	ssize_t n = read(fd, out, sizeof(*out));
	close(fd);
	return n == (ssize_t)sizeof(*out) && out->magic == VAYU_CELL_MAGIC && out->version == VAYU_CELL_VERSION;
}

static BOOL read_voice_status(struct vayu_voice_status *out, BOOL doRefresh) {
	memset(out, 0, sizeof(*out));
	int fd = open("/dev/vayu-voice", O_RDWR);
	if (fd < 0) return NO;
	if (doRefresh) (void)ioctl(fd, VAYU_VOICE_IOC_REFRESH);
	int r = ioctl(fd, VAYU_VOICE_IOC_STATUS, out);
	close(fd);
	return r == 0;
}

static NSString *radio_name(uint8_t r) {
	switch (r) {
	case 4: return @"GSM";
	case 5: return @"UMTS";
	case 8: return @"LTE";
	case 0x0c: return @"5G";
	default: return @"—";
	}
}

static NSString *sim_state_name(uint8_t s) {
	switch (s) {
	case 1: return @"Нет SIM";
	case 2: return @"Найдена";
	case 3: return @"Нужен PIN";
	case 4: return @"Готова (READY)";
	case 5: return @"Ошибка SIM";
	default: return @"Неизвестно";
	}
}

static NSString *reg_state_name(uint8_t s) {
	switch (s) {
	case 0: return @"Нет сети";
	case 1: return @"В сети";
	case 2: return @"Поиск сети...";
	case 3: return @"Отклонена";
	default: return @"Неизвестно";
	}
}

static NSString *call_state_name(uint8_t s) {
	switch (s) {
	case 0: return @"Нет вызова";
	case 1: return @"Набор номера...";
	case 2: return @"Входящий вызов";
	case 3: return @"Разговор";
	case 4: return @"Соединение...";
	case 5: return @"Гудки...";
	case 6: return @"Удержание";
	case 7: return @"Ожидание";
	case 8: return @"Завершение...";
	case 9: return @"Завершён";
	default: return @"Активен";
	}
}

static NSString *en1_ipv4_string(void) {
	struct ifaddrs *ifap = NULL;
	NSString *res = @"Ожидание IPA / нет IP";
	if (getifaddrs(&ifap) != 0) return res;
	for (struct ifaddrs *p = ifap; p != NULL; p = p->ifa_next) {
		if (p->ifa_name && strcmp(p->ifa_name, "en1") == 0 && p->ifa_addr && p->ifa_addr->sa_family == AF_INET) {
			char buf[INET_ADDRSTRLEN] = {0};
			struct sockaddr_in *sin = (struct sockaddr_in *)p->ifa_addr;
			if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
				res = [NSString stringWithUTF8String:buf];
				break;
			}
		}
	}
	freeifaddrs(ifap);
	return res;
}

/* =========================================================================
 * Tab 1: Keypad / Voice Calls
 * ========================================================================= */
@interface KeypadViewController : UIViewController
@property (nonatomic, strong) NSMutableString *dialedNumber;
@property (nonatomic, strong) UILabel *carrierBanner;
@property (nonatomic, strong) UILabel *numberLabel;
@property (nonatomic, strong) UIView *callBanner;
@property (nonatomic, strong) UILabel *callStatusLabel;
@property (nonatomic, strong) UIButton *answerBtn;
@property (nonatomic, strong) UIButton *hangupBtn;
@property (nonatomic, strong) NSTimer *pollTimer;
@property (nonatomic, assign) uint8_t activeCallId;
@end

@implementation KeypadViewController

- (void)viewDidLoad {
	[super viewDidLoad];
	self.view.backgroundColor = [UIColor systemBackgroundColor];
	self.dialedNumber = [NSMutableString string];
	self.activeCallId = 1;

	CGFloat W = self.view.bounds.size.width;
	CGFloat top = 56;

	self.carrierBanner = [[UILabel alloc] initWithFrame:CGRectMake(16, top, W - 32, 24)];
	self.carrierBanner.font = [UIFont systemFontOfSize:13 weight:UIFontWeightSemibold];
	self.carrierBanner.textAlignment = NSTextAlignmentCenter;
	self.carrierBanner.textColor = [UIColor secondaryLabelColor];
	self.carrierBanner.text = @"Поиск сети...";
	[self.view addSubview:self.carrierBanner];

	/* Active call overlay banner */
	self.callBanner = [[UIView alloc] initWithFrame:CGRectMake(16, top + 28, W - 32, 64)];
	self.callBanner.backgroundColor = [UIColor colorWithRed:0.10 green:0.55 blue:0.25 alpha:0.95];
	self.callBanner.layer.cornerRadius = 16;
	self.callBanner.hidden = YES;
	[self.view addSubview:self.callBanner];

	self.callStatusLabel = [[UILabel alloc] initWithFrame:CGRectMake(14, 8, W - 180, 48)];
	self.callStatusLabel.font = [UIFont systemFontOfSize:15 weight:UIFontWeightSemibold];
	self.callStatusLabel.textColor = [UIColor whiteColor];
	self.callStatusLabel.numberOfLines = 2;
	[self.callBanner addSubview:self.callStatusLabel];

	self.answerBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	self.answerBtn.frame = CGRectMake(W - 170, 14, 68, 36);
	self.answerBtn.backgroundColor = [UIColor systemGreenColor];
	[self.answerBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	[self.answerBtn setTitle:@"Отв." forState:UIControlStateNormal];
	self.answerBtn.titleLabel.font = [UIFont boldSystemFontOfSize:14];
	self.answerBtn.layer.cornerRadius = 10;
	[self.answerBtn addTarget:self action:@selector(answerCall) forControlEvents:UIControlEventTouchUpInside];
	[self.callBanner addSubview:self.answerBtn];

	self.hangupBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	self.hangupBtn.frame = CGRectMake(W - 96, 14, 54, 36);
	self.hangupBtn.backgroundColor = [UIColor systemRedColor];
	[self.hangupBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	[self.hangupBtn setTitle:@"Сбр." forState:UIControlStateNormal];
	self.hangupBtn.titleLabel.font = [UIFont boldSystemFontOfSize:14];
	self.hangupBtn.layer.cornerRadius = 10;
	[self.hangupBtn addTarget:self action:@selector(hangupCall) forControlEvents:UIControlEventTouchUpInside];
	[self.callBanner addSubview:self.hangupBtn];

	self.numberLabel = [[UILabel alloc] initWithFrame:CGRectMake(20, top + 100, W - 40, 52)];
	self.numberLabel.font = [UIFont monospacedDigitSystemFontOfSize:34 weight:UIFontWeightRegular];
	self.numberLabel.textAlignment = NSTextAlignmentCenter;
	self.numberLabel.adjustsFontSizeToFitWidth = YES;
	self.numberLabel.minimumScaleFactor = 0.5;
	self.numberLabel.text = @"";
	[self.view addSubview:self.numberLabel];

	/* 3x4 iOS circular keypad */
	NSArray *digits = @[@"1",@"2",@"3",@"4",@"5",@"6",@"7",@"8",@"9",@"*",@"0",@"#"];
	NSArray *subs   = @[@"",@"ABC",@"DEF",@"GHI",@"JKL",@"MNO",@"PQRS",@"TUV",@"WXYZ",@"",@"+",@""];
	CGFloat btnSize = 74;
	CGFloat hGap = 22;
	CGFloat vGap = 14;
	CGFloat gridW = btnSize * 3 + hGap * 2;
	CGFloat startX = (W - gridW) / 2.0;
	CGFloat startY = top + 168;

	for (NSInteger i = 0; i < 12; i++) {
		NSInteger row = i / 3;
		NSInteger col = i % 3;
		CGRect f = CGRectMake(startX + col * (btnSize + hGap), startY + row * (btnSize + vGap), btnSize, btnSize);
		UIButton *b = [UIButton buttonWithType:UIButtonTypeSystem];
		b.frame = f;
		b.backgroundColor = [UIColor secondarySystemFillColor];
		b.layer.cornerRadius = btnSize / 2.0;
		b.tag = i;
		[b addTarget:self action:@selector(digitTapped:) forControlEvents:UIControlEventTouchUpInside];

		UILabel *d = [[UILabel alloc] initWithFrame:CGRectMake(0, 12, btnSize, 34)];
		d.text = digits[i];
		d.font = [UIFont systemFontOfSize:30 weight:UIFontWeightRegular];
		d.textAlignment = NSTextAlignmentCenter;
		d.textColor = [UIColor labelColor];
		[b addSubview:d];

		UILabel *s = [[UILabel alloc] initWithFrame:CGRectMake(0, 46, btnSize, 14)];
		s.text = subs[i];
		s.font = [UIFont systemFontOfSize:10 weight:UIFontWeightBold];
		s.textAlignment = NSTextAlignmentCenter;
		s.textColor = [UIColor secondaryLabelColor];
		[b addSubview:s];

		if (i == 10) {
			UILongPressGestureRecognizer *lp = [[UILongPressGestureRecognizer alloc] initWithTarget:self action:@selector(zeroLongPress:)];
			[b addGestureRecognizer:lp];
		}
		[self.view addSubview:b];
	}

	/* Bottom action row: SOS (112) | Call (Green) | Backspace */
	CGFloat actionY = startY + 4 * (btnSize + vGap) + 6;

	UIButton *sosBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	sosBtn.frame = CGRectMake(startX, actionY + 12, btnSize, 50);
	sosBtn.backgroundColor = [UIColor colorWithRed:0.85 green:0.15 blue:0.15 alpha:0.15];
	[sosBtn setTitle:@"112" forState:UIControlStateNormal];
	[sosBtn setTitleColor:[UIColor systemRedColor] forState:UIControlStateNormal];
	sosBtn.titleLabel.font = [UIFont boldSystemFontOfSize:18];
	sosBtn.layer.cornerRadius = 16;
	[sosBtn addTarget:self action:@selector(sosTapped) forControlEvents:UIControlEventTouchUpInside];
	[self.view addSubview:sosBtn];

	UIButton *callBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	callBtn.frame = CGRectMake(startX + (btnSize + hGap), actionY, btnSize, btnSize);
	callBtn.backgroundColor = [UIColor systemGreenColor];
	callBtn.layer.cornerRadius = btnSize / 2.0;
	[callBtn setTitle:@"Вызов" forState:UIControlStateNormal];
	[callBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	callBtn.titleLabel.font = [UIFont boldSystemFontOfSize:17];
	[callBtn addTarget:self action:@selector(callTapped) forControlEvents:UIControlEventTouchUpInside];
	[self.view addSubview:callBtn];

	UIButton *delBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	delBtn.frame = CGRectMake(startX + 2 * (btnSize + hGap), actionY + 12, btnSize, 50);
	[delBtn setTitle:@"⌫" forState:UIControlStateNormal];
	[delBtn setTitleColor:[UIColor labelColor] forState:UIControlStateNormal];
	delBtn.titleLabel.font = [UIFont systemFontOfSize:26];
	[delBtn addTarget:self action:@selector(backspaceTapped) forControlEvents:UIControlEventTouchUpInside];
	[self.view addSubview:delBtn];

	[self refreshStatus];
	self.pollTimer = [NSTimer scheduledTimerWithTimeInterval:2.0 target:self selector:@selector(refreshStatus) userInfo:nil repeats:YES];
}

- (void)digitTapped:(UIButton *)sender {
	static NSString *const map = @"123456789*0#";
	if (self.dialedNumber.length >= 24) return;
	[self.dialedNumber appendString:[map substringWithRange:NSMakeRange(sender.tag, 1)]];
	self.numberLabel.text = self.dialedNumber;
	UIImpactFeedbackGenerator *h = [[UIImpactFeedbackGenerator alloc] initWithStyle:UIImpactFeedbackStyleLight];
	[h impactOccurred];
}

- (void)zeroLongPress:(UILongPressGestureRecognizer *)gr {
	if (gr.state != UIGestureRecognizerStateBegan) return;
	if (self.dialedNumber.length >= 24) return;
	[self.dialedNumber appendString:@"+"];
	self.numberLabel.text = self.dialedNumber;
}

- (void)backspaceTapped {
	if (self.dialedNumber.length > 0) {
		[self.dialedNumber deleteCharactersInRange:NSMakeRange(self.dialedNumber.length - 1, 1)];
		self.numberLabel.text = self.dialedNumber;
	}
}

- (void)performDial:(NSString *)num emergency:(BOOL)isEmergency {
	if (num.length == 0) return;
	int fd = open("/dev/vayu-voice", O_RDWR);
	if (fd < 0) {
		[self showAlert:@"Ошибка" message:@"Устройство /dev/vayu-voice недоступно."];
		return;
	}
	struct vayu_voice_dial req;
	memset(&req, 0, sizeof(req));
	strncpy(req.number, num.UTF8String, sizeof(req.number) - 1);
	req.call_type = isEmergency ? VAYU_VOICE_CALL_EMERGENCY : VAYU_VOICE_CALL_VOICE;
	int r = ioctl(fd, VAYU_VOICE_IOC_DIAL, &req);
	close(fd);
	if (r < 0) {
		[self showAlert:@"Сбой вызова" message:[NSString stringWithFormat:@"Не удалось позвонить на %@ (QMI err %u, errno %d)", num, req.qmi_error, errno]];
	} else {
		if (req.call_id) self.activeCallId = req.call_id;
		[self refreshStatus];
	}
}

- (void)callTapped {
	if (self.dialedNumber.length == 0) return;
	BOOL isEmerg = [self.dialedNumber isEqualToString:@"112"] || [self.dialedNumber isEqualToString:@"911"];
	if (isEmerg) {
		[self confirmEmergency:self.dialedNumber];
	} else {
		[self performDial:self.dialedNumber emergency:NO];
	}
}

- (void)sosTapped {
	[self confirmEmergency:@"112"];
}

- (void)confirmEmergency:(NSString *)num {
	UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Экстренный вызов"
	    message:[NSString stringWithFormat:@"Вы действительно хотите позвонить на %@?", num]
	    preferredStyle:UIAlertControllerStyleAlert];
	[ac addAction:[UIAlertAction actionWithTitle:@"Отмена" style:UIAlertActionStyleCancel handler:nil]];
	[ac addAction:[UIAlertAction actionWithTitle:@"Позвонить" style:UIAlertActionStyleDestructive handler:^(UIAlertAction *a) {
		[self performDial:num emergency:YES];
	}]];
	[self presentViewController:ac animated:YES completion:nil];
}

- (void)answerCall {
	int fd = open("/dev/vayu-voice", O_RDWR);
	if (fd < 0) return;
	struct vayu_voice_call_op op = { .call_id = self.activeCallId ? self.activeCallId : 1 };
	(void)ioctl(fd, VAYU_VOICE_IOC_ANSWER, &op);
	close(fd);
	[self refreshStatus];
}

- (void)hangupCall {
	int fd = open("/dev/vayu-voice", O_RDWR);
	if (fd < 0) return;
	struct vayu_voice_call_op op = { .call_id = self.activeCallId ? self.activeCallId : 1 };
	(void)ioctl(fd, VAYU_VOICE_IOC_END, &op);
	close(fd);
	[self refreshStatus];
}

- (void)refreshStatus {
	struct vayu_cell_record cell;
	if (read_cell_record(&cell)) {
		NSString *op = cell.operator_name[0] ? [NSString stringWithUTF8String:cell.operator_name] : reg_state_name(cell.reg_state);
		NSString *sig = cell.signal_dbm > -200 ? [NSString stringWithFormat:@"%d dBm", cell.signal_dbm] : @"—";
		self.carrierBanner.text = [NSString stringWithFormat:@"%@ • %@ • %@", op, radio_name(cell.radio), sig];
		self.carrierBanner.textColor = (cell.reg_state == 1) ? [UIColor systemGreenColor] : [UIColor secondaryLabelColor];
	} else {
		self.carrierBanner.text = @"Модем не запущен";
		self.carrierBanner.textColor = [UIColor secondaryLabelColor];
	}

	struct vayu_voice_status vst;
	if (read_voice_status(&vst, NO) && vst.call_state != 0 && vst.call_state != 9) {
		self.callBanner.hidden = NO;
		if (vst.call_id) self.activeCallId = vst.call_id;
		NSString *num = vst.number[0] ? [NSString stringWithUTF8String:vst.number] : @"Вызов";
		self.callStatusLabel.text = [NSString stringWithFormat:@"%@\n%@", call_state_name(vst.call_state), num];
		self.answerBtn.hidden = (vst.call_state != 2);
	} else {
		self.callBanner.hidden = YES;
	}
}

- (void)showAlert:(NSString *)title message:(NSString *)msg {
	UIAlertController *ac = [UIAlertController alertControllerWithTitle:title message:msg preferredStyle:UIAlertControllerStyleAlert];
	[ac addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:ac animated:YES completion:nil];
}

@end

/* =========================================================================
 * Tab 2: SMS Messages (/dev/vayu-sms)
 * ========================================================================= */
@interface SMSViewController : UITableViewController
@property (nonatomic, strong) NSMutableArray<NSDictionary *> *messages;
@end

@implementation SMSViewController

- (void)viewDidLoad {
	[super viewDidLoad];
	self.title = @"Сообщения";
	self.messages = [NSMutableArray array];
	self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemRefresh target:self action:@selector(refreshSMS)];
	self.navigationItem.rightBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemCompose target:self action:@selector(composeSMS)];
	[self loadInbox];
}

- (void)loadInbox {
	[self.messages removeAllObjects];
	int fd = open("/dev/vayu-sms", O_RDWR);
	if (fd >= 0) {
		struct vayu_sms_count cnt = {0};
		if (ioctl(fd, VAYU_SMS_IOC_COUNT, &cnt) == 0 && cnt.next_seq > 1) {
			for (uint32_t seq = cnt.next_seq - 1; seq >= 1; seq--) {
				struct vayu_sms_get g = { .seq = seq };
				if (ioctl(fd, VAYU_SMS_IOC_GET, &g) == 0) {
					NSString *num = [NSString stringWithUTF8String:g.message.number] ?: @"?";
					NSString *txt = [NSString stringWithUTF8String:g.message.text] ?: @"";
					NSString *ts  = [NSString stringWithUTF8String:g.message.timestamp] ?: @"";
					[self.messages addObject:@{
						@"seq": @(g.message.seq),
						@"number": num,
						@"text": txt,
						@"time": ts
					}];
				}
				if (seq == 1) break;
			}
		}
		close(fd);
	}
	[self.tableView reloadData];
}

- (void)refreshSMS {
	int fd = open("/dev/vayu-sms", O_RDWR);
	if (fd >= 0) {
		uint32_t store = 0;
		(void)ioctl(fd, VAYU_SMS_IOC_REFRESH, &store);
		close(fd);
	}
	[self loadInbox];
}

- (void)composeSMS {
	UIAlertController *ac = [UIAlertController alertControllerWithTitle:@"Новое SMS" message:@"Введите номер и текст сообщения" preferredStyle:UIAlertControllerStyleAlert];
	[ac addTextFieldWithConfigurationHandler:^(UITextField *tf) {
		tf.placeholder = @"+79...";
		tf.keyboardType = UIKeyboardTypePhonePad;
	}];
	[ac addTextFieldWithConfigurationHandler:^(UITextField *tf) {
		tf.placeholder = @"Текст сообщения";
	}];
	[ac addAction:[UIAlertAction actionWithTitle:@"Отмена" style:UIAlertActionStyleCancel handler:nil]];
	[ac addAction:[UIAlertAction actionWithTitle:@"Отправить" style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
		NSString *num = ac.textFields[0].text;
		NSString *txt = ac.textFields[1].text;
		if (num.length == 0 || txt.length == 0) return;
		int fd = open("/dev/vayu-sms", O_RDWR);
		if (fd < 0) return;
		struct vayu_sms_send s;
		memset(&s, 0, sizeof(s));
		strncpy(s.number, num.UTF8String, sizeof(s.number) - 1);
		const char *utf8 = txt.UTF8String;
		size_t tlen = strlen(utf8);
		if (tlen >= sizeof(s.text)) tlen = sizeof(s.text) - 1;
		memcpy(s.text, utf8, tlen);
		s.text_length = (uint32_t)tlen;
		int r = ioctl(fd, VAYU_SMS_IOC_SEND, &s);
		close(fd);
		NSString *msg = (r == 0) ? [NSString stringWithFormat:@"SMS отправлено на %@ (id %u)", num, s.message_id]
		                         : [NSString stringWithFormat:@"Ошибка отправки (errno %d)", errno];
		UIAlertController *res = [UIAlertController alertControllerWithTitle:@"SMS" message:msg preferredStyle:UIAlertControllerStyleAlert];
		[res addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
		[self presentViewController:res animated:YES completion:nil];
	}]];
	[self presentViewController:ac animated:YES completion:nil];
}

- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)section {
	return self.messages.count > 0 ? self.messages.count : 1;
}

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip {
	UITableViewCell *cell = [tv dequeueReusableCellWithIdentifier:@"sms"];
	if (!cell) cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:@"sms"];
	if (self.messages.count == 0) {
		cell.textLabel.text = @"Нет сообщений";
		cell.detailTextLabel.text = @"Нажмите обновить для чтения SIM";
		cell.detailTextLabel.numberOfLines = 1;
		return cell;
	}
	NSDictionary *m = self.messages[ip.row];
	cell.textLabel.text = [NSString stringWithFormat:@"%@   %@", m[@"number"], m[@"time"]];
	cell.textLabel.font = [UIFont systemFontOfSize:14 weight:UIFontWeightSemibold];
	cell.detailTextLabel.text = m[@"text"];
	cell.detailTextLabel.numberOfLines = 0;
	cell.detailTextLabel.font = [UIFont systemFontOfSize:15];
	return cell;
}

- (void)tableView:(UITableView *)tv commitEditingStyle:(UITableViewCellEditingStyle)style forRowAtIndexPath:(NSIndexPath *)ip {
	if (style == UITableViewCellEditingStyleDelete && ip.row < (NSInteger)self.messages.count) {
		uint32_t seq = [self.messages[ip.row][@"seq"] unsignedIntValue];
		int fd = open("/dev/vayu-sms", O_RDWR);
		if (fd >= 0) {
			struct vayu_sms_delete d = { .seq = seq };
			(void)ioctl(fd, VAYU_SMS_IOC_DELETE, &d);
			close(fd);
		}
		[self loadInbox];
	}
}

@end

/* =========================================================================
 * Tab 3: Cellular / Tele2 Network Status (/dev/vayu-cell + en1)
 * ========================================================================= */
@interface NetworkViewController : UITableViewController
@property (nonatomic, strong) NSArray<NSArray<NSArray<NSString *> *> *> *sections;
@property (nonatomic, strong) NSTimer *timer;
@end

@implementation NetworkViewController

- (instancetype)init {
	return [super initWithStyle:UITableViewStyleInsetGrouped];
}

- (void)viewDidLoad {
	[super viewDidLoad];
	self.title = @"Сотовая сеть";
	[self reloadData];
	self.timer = [NSTimer scheduledTimerWithTimeInterval:3.0 target:self selector:@selector(reloadData) userInfo:nil repeats:YES];
}

- (void)reloadData {
	struct vayu_cell_record c;
	BOOL ok = read_cell_record(&c);
	struct vayu_voice_status v;
	BOOL vok = read_voice_status(&v, NO);

	NSString *op = (ok && c.operator_name[0]) ? [NSString stringWithUTF8String:c.operator_name] : @"—";
	NSString *plmn = ok ? [NSString stringWithFormat:@"%u / %u", c.mcc, c.mnc] : @"—";
	NSString *sig = (ok && c.signal_dbm > -200) ? [NSString stringWithFormat:@"%d dBm (RSRQ %d dB)", c.signal_dbm, c.rsrq_db] : @"—";
	NSString *cid = (ok && c.cid != 0xffffffffu) ? [NSString stringWithFormat:@"0x%x", c.cid] : @"—";
	NSString *iccid = (ok && c.iccid_tail[0]) ? [NSString stringWithUTF8String:c.iccid_tail] : @"—";
	NSString *imsi = (ok && c.imsi_tail[0]) ? [NSString stringWithUTF8String:c.imsi_tail] : @"—";

	self.sections = @[
		@[
			@[@"Оператор", op],
			@[@"Статус", ok ? reg_state_name(c.reg_state) : @"Нет данных"],
			@[@"Технология", ok ? radio_name(c.radio) : @"—"],
			@[@"Сигнал", sig],
			@[@"MCC / MNC", plmn],
			@[@"Cell ID", cid]
		],
		@[
			@[@"SIM-карта", ok ? sim_state_name(c.sim_state) : @"—"],
			@[@"ICCID", iccid],
			@[@"IMSI", imsi]
		],
		@[
			@[@"QMI Voice (0x09)", (vok && v.service_up) ? @"Активен" : @"Недоступен"],
			@[@"Интерфейс en1", en1_ipv4_string()]
		]
	];
	[self.tableView reloadData];
}

- (NSInteger)numberOfSectionsInTableView:(UITableView *)tv { return self.sections.count; }
- (NSInteger)tableView:(UITableView *)tv numberOfRowsInSection:(NSInteger)s { return self.sections[s].count; }

- (NSString *)tableView:(UITableView *)tv titleForHeaderInSection:(NSInteger)s {
	if (s == 0) return @"Сеть";
	if (s == 1) return @"SIM-карта";
	return @"Службы";
}

- (UITableViewCell *)tableView:(UITableView *)tv cellForRowAtIndexPath:(NSIndexPath *)ip {
	UITableViewCell *cell = [tv dequeueReusableCellWithIdentifier:@"net"];
	if (!cell) cell = [[UITableViewCell alloc] initWithStyle:UITableViewCellStyleValue1 reuseIdentifier:@"net"];
	cell.selectionStyle = UITableViewCellSelectionStyleNone;
	NSArray<NSString *> *row = self.sections[ip.section][ip.row];
	cell.textLabel.text = row[0];
	cell.detailTextLabel.text = row[1];
	return cell;
}

@end

/* =========================================================================
 * AppDelegate & main()
 * ========================================================================= */
@interface VayuPhoneAppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation VayuPhoneAppDelegate

- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
	self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];

	KeypadViewController *kp = [[KeypadViewController alloc] init];
	kp.tabBarItem = [[UITabBarItem alloc] initWithTitle:@"Клавиши" image:[UIImage systemImageNamed:@"circle.grid.3x3.fill"] tag:0];

	SMSViewController *sms = [[SMSViewController alloc] init];
	UINavigationController *smsNav = [[UINavigationController alloc] initWithRootViewController:sms];
	smsNav.tabBarItem = [[UITabBarItem alloc] initWithTitle:@"SMS" image:[UIImage systemImageNamed:@"message.fill"] tag:1];

	NetworkViewController *net = [[NetworkViewController alloc] init];
	UINavigationController *netNav = [[UINavigationController alloc] initWithRootViewController:net];
	netNav.tabBarItem = [[UITabBarItem alloc] initWithTitle:@"Сеть" image:[UIImage systemImageNamed:@"antenna.radiowaves.left.and.right"] tag:2];

	UITabBarController *tabs = [[UITabBarController alloc] init];
	tabs.viewControllers = @[kp, smsNav, netNav];
	tabs.tabBar.tintColor = [UIColor systemGreenColor];

	self.window.rootViewController = tabs;
	[self.window makeKeyAndVisible];
	return YES;
}

@end

int main(int argc, char **argv) {
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([VayuPhoneAppDelegate class]));
	}
}
