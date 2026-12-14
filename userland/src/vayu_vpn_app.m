#include <errno.h>
#import <AVFoundation/AVFoundation.h>
#import <UIKit/UIKit.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static NSString *const kWorkDir = @"/var/mobile/Library/VayuVPN";
static NSString *const kConfigPath = @"/var/mobile/Library/VayuVPN/config.json";
static NSString *const kEnabledPath = @"/var/mobile/Library/VayuVPN/enabled";
static NSString *const kReloadPath = @"/var/mobile/Library/VayuVPN/reload";
static NSString *const kPidPath = @"/var/mobile/Library/VayuVPN/xray.pid";
static NSString *const kLogPath = @"/var/mobile/Library/VayuVPN/xray.log";
static NSString *const kPrefLinkKey = @"VayuVPN_LastLink";
static NSString *const kOldSubURL = @"https://key.prosvet.top/sub?token=xnB_YBsV0bpZn27YuyR7IJbFMWB6GUcI4e3_NXwkvGdVPzNeoUKtHpdwNf1-SyxWNjoJyKQBGZ32lEiUbXyi";
static NSString *const kDefaultSubURL = @"https://key.prosvet.top/sub?token=XhZxpbSPMvJvAWs0nlTJYOodH93NsBSSDIJNlyyXvoCFhHeTKTV-TsUjnl-6YPMBf0kRxLIurGop6l5Ej1G4";
static const char *kXrayBin = "/redwood/bin/xray";
static const char *kProxyBin = "/redwood/bin/vayu_proxy";

static void set_system_proxy(BOOL enable) {
	pid_t p = 0;
	char *argv_on[] = {(char *)kProxyBin, (char *)"on", (char *)"127.0.0.1", (char *)"10809", (char *)"10808", NULL};
	char *argv_off[] = {(char *)kProxyBin, (char *)"off", NULL};
	if (posix_spawn(&p, kProxyBin, NULL, NULL, enable ? argv_on : argv_off, environ) == 0 && p > 0) {
		int st = 0;
		waitpid(p, &st, 0);
	}
}

static NSData *decode_base64_flex(NSString *s) {
	if (!s.length) return nil;
	NSString *clean = [[s stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]]
	    stringByReplacingOccurrencesOfString:@"-" withString:@"+"];
	clean = [clean stringByReplacingOccurrencesOfString:@"_" withString:@"/"];
	while (clean.length % 4 != 0) {
		clean = [clean stringByAppendingString:@"="];
	}
	return [[NSData alloc] initWithBase64EncodedString:clean options:NSDataBase64DecodingIgnoreUnknownCharacters];
}

static NSDictionary *parse_query_items(NSURLComponents *comps) {
	NSMutableDictionary *d = [NSMutableDictionary dictionary];
	for (NSURLQueryItem *item in comps.queryItems) {
		if (item.name && item.value) {
			d[item.name] = item.value;
		}
	}
	return d;
}

static NSDictionary *build_stream_settings(NSDictionary *q, NSString *host) {
	NSString *net = q[@"type"] ?: q[@"net"] ?: @"tcp";
	NSString *sec = q[@"security"] ?: @"none";
	NSMutableDictionary *ss = [NSMutableDictionary dictionary];
	ss[@"network"] = net;
	ss[@"security"] = sec;

	if ([sec isEqualToString:@"tls"]) {
		NSMutableDictionary *tls = [NSMutableDictionary dictionary];
		tls[@"serverName"] = q[@"sni"] ?: q[@"host"] ?: host ?: @"";
		if (q[@"fp"]) tls[@"fingerprint"] = q[@"fp"];
		if ([q[@"allowInsecure"] isEqualToString:@"1"] || [q[@"insecure"] isEqualToString:@"1"]) {
			tls[@"allowInsecure"] = @YES;
		}
		if (q[@"alpn"]) {
			tls[@"alpn"] = [q[@"alpn"] componentsSeparatedByString:@","];
		}
		ss[@"tlsSettings"] = tls;
	} else if ([sec isEqualToString:@"reality"]) {
		NSMutableDictionary *rl = [NSMutableDictionary dictionary];
		rl[@"serverName"] = q[@"sni"] ?: host ?: @"";
		rl[@"fingerprint"] = q[@"fp"] ?: @"chrome";
		rl[@"publicKey"] = q[@"pbk"] ?: @"";
		if (q[@"sid"]) rl[@"shortId"] = q[@"sid"];
		if (q[@"spx"]) rl[@"spiderX"] = q[@"spx"];
		ss[@"realitySettings"] = rl;
	}

	if ([net isEqualToString:@"ws"]) {
		NSMutableDictionary *ws = [NSMutableDictionary dictionary];
		ws[@"path"] = q[@"path"] ?: @"/";
		if (q[@"host"]) ws[@"headers"] = @{@"Host": q[@"host"]};
		ss[@"wsSettings"] = ws;
	} else if ([net isEqualToString:@"grpc"]) {
		NSMutableDictionary *grpc = [NSMutableDictionary dictionary];
		if (q[@"serviceName"]) grpc[@"serviceName"] = q[@"serviceName"];
		if ([q[@"mode"] isEqualToString:@"multi"]) grpc[@"multiMode"] = @YES;
		ss[@"grpcSettings"] = grpc;
	} else if ([net isEqualToString:@"xhttp"] || [net isEqualToString:@"splithttp"]) {
		NSMutableDictionary *xh = [NSMutableDictionary dictionary];
		xh[@"path"] = q[@"path"] ?: @"/";
		if (q[@"host"]) xh[@"host"] = q[@"host"];
		if (q[@"mode"]) xh[@"mode"] = q[@"mode"];
		ss[@"xhttpSettings"] = xh;
	}
	return ss;
}

static NSDictionary *outbound_from_uri(NSString *raw, NSString **outErr) {
	NSString *uri = [raw stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	if ([uri hasPrefix:@"vmess://"]) {
		NSData *d = decode_base64_flex([uri substringFromIndex:8]);
		if (!d) { if (outErr) *outErr = @"Invalid base64 in vmess://"; return nil; }
		NSDictionary *j = [NSJSONSerialization JSONObjectWithData:d options:0 error:nil];
		if (![j isKindOfClass:[NSDictionary class]]) { if (outErr) *outErr = @"Invalid JSON in vmess://"; return nil; }
		NSString *add = j[@"add"] ?: @"";
		NSInteger port = [j[@"port"] integerValue];
		NSString *uid = j[@"id"] ?: @"";
		NSDictionary *q = @{
			@"type": j[@"net"] ?: @"tcp",
			@"security": ([j[@"tls"] isEqualToString:@"tls"] ? @"tls" : @"none"),
			@"sni": j[@"sni"] ?: j[@"host"] ?: add,
			@"host": j[@"host"] ?: @"",
			@"path": j[@"path"] ?: @"/",
			@"fp": j[@"fp"] ?: @""
		};
		return @{
			@"protocol": @"vmess",
			@"settings": @{
				@"address": add,
				@"port": @(port),
				@"id": uid,
				@"security": j[@"scy"] ?: @"auto"
			},
			@"streamSettings": build_stream_settings(q, add)
		};
	}

	if ([uri hasPrefix:@"ss://"]) {
		NSString *body = [uri substringFromIndex:5];
		NSRange hash = [body rangeOfString:@"#"];
		if (hash.location != NSNotFound) body = [body substringToIndex:hash.location];
		NSRange at = [body rangeOfString:@"@"];
		NSString *userinfo = nil, *hostport = nil;
		if (at.location != NSNotFound) {
			NSString *u = [body substringToIndex:at.location];
			hostport = [body substringFromIndex:at.location + 1];
			NSData *d = decode_base64_flex(u);
			userinfo = d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : u;
		} else {
			NSData *d = decode_base64_flex(body);
			NSString *full = d ? [[NSString alloc] initWithData:d encoding:NSUTF8StringEncoding] : nil;
			NSRange at2 = full ? [full rangeOfString:@"@"] : NSMakeRange(NSNotFound, 0);
			if (at2.location == NSNotFound) { if (outErr) *outErr = @"Invalid ss:// format"; return nil; }
			userinfo = [full substringToIndex:at2.location];
			hostport = [full substringFromIndex:at2.location + 1];
		}
		NSRange qm = [hostport rangeOfString:@"?"];
		if (qm.location != NSNotFound) hostport = [hostport substringToIndex:qm.location];
		NSRange col = [userinfo rangeOfString:@":"];
		NSRange col2 = [hostport rangeOfString:@":" options:NSBackwardsSearch];
		if (col.location == NSNotFound || col2.location == NSNotFound) {
			if (outErr) *outErr = @"Invalid ss:// credentials/host";
			return nil;
		}
		NSString *method = [userinfo substringToIndex:col.location];
		NSString *pass = [userinfo substringFromIndex:col.location + 1];
		NSString *host = [[hostport substringToIndex:col2.location] stringByTrimmingCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@"[]"]];
		NSInteger port = [[hostport substringFromIndex:col2.location + 1] integerValue];
		return @{
			@"protocol": @"shadowsocks",
			@"settings": @{
				@"servers": @[@{
					@"address": host,
					@"port": @(port),
					@"method": method,
					@"password": pass
				}]
			}
		};
	}

	NSURLComponents *comps = [NSURLComponents componentsWithString:uri];
	if (!comps || !comps.host || !comps.port) {
		if (outErr) *outErr = @"Cannot parse URI (check host/port)";
		return nil;
	}
	NSDictionary *q = parse_query_items(comps);
	NSString *scheme = comps.scheme.lowercaseString;
	if ([scheme isEqualToString:@"vless"]) {
		NSMutableDictionary *s = [@{
			@"address": comps.host,
			@"port": comps.port,
			@"id": comps.user ?: @"",
			@"encryption": q[@"encryption"] ?: @"none"
		} mutableCopy];
		if ([q[@"flow"] length] > 0) s[@"flow"] = q[@"flow"];
		return @{
			@"protocol": @"vless",
			@"settings": s,
			@"streamSettings": build_stream_settings(q, comps.host)
		};
	}
	if ([scheme isEqualToString:@"trojan"]) {
		return @{
			@"protocol": @"trojan",
			@"settings": @{
				@"servers": @[@{
					@"address": comps.host,
					@"port": comps.port,
					@"password": comps.user ?: @""
				}]
			},
			@"streamSettings": build_stream_settings(q, comps.host)
		};
	}
	if (outErr) *outErr = [NSString stringWithFormat:@"Unsupported scheme: %@", scheme];
	return nil;
}

static NSArray<NSString *> *extract_uri_list(NSString *text) {
	NSString *trimmed = [text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	NSMutableArray<NSString *> *list = [NSMutableArray array];
	NSArray<NSString *> *lines = [trimmed componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]];
	for (NSString *line in lines) {
		NSString *l = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
		if ([l hasPrefix:@"vless://"] || [l hasPrefix:@"vmess://"] || [l hasPrefix:@"trojan://"] || [l hasPrefix:@"ss://"]) {
			[list addObject:l];
		}
	}
	if (list.count == 0) {
		NSData *b = decode_base64_flex(trimmed);
		if (b) {
			NSString *decoded = [[NSString alloc] initWithData:b encoding:NSUTF8StringEncoding];
			for (NSString *line in [decoded componentsSeparatedByCharactersInSet:[NSCharacterSet newlineCharacterSet]]) {
				NSString *l = [line stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
				if ([l hasPrefix:@"vless://"] || [l hasPrefix:@"vmess://"] || [l hasPrefix:@"trojan://"] || [l hasPrefix:@"ss://"]) {
					[list addObject:l];
				}
			}
		}
	}
	return list;
}

static NSString *display_name_for_uri(NSString *uri) {
	NSRange hash = [uri rangeOfString:@"#"];
	if (hash.location != NSNotFound && hash.location + 1 < uri.length) {
		NSString *frag = [[uri substringFromIndex:hash.location + 1] stringByRemovingPercentEncoding];
		if (frag.length > 0) return frag;
	}
	NSURLComponents *c = [NSURLComponents componentsWithString:uri];
	if (c.host.length > 0) return [NSString stringWithFormat:@"%@:%@", c.host, c.port ?: @""];
	return [uri substringToIndex:MIN((NSUInteger)36, uri.length)];
}

static NSDictionary *normalize_outbound(NSDictionary *o) {
	NSString *proto = o[@"protocol"];
	NSDictionary *s = o[@"settings"];
	if (([proto isEqualToString:@"vless"] || [proto isEqualToString:@"vmess"]) &&
	    [s isKindOfClass:[NSDictionary class]] && [s[@"vnext"] isKindOfClass:[NSArray class]]) {
		NSDictionary *vn = [s[@"vnext"] firstObject];
		if ([vn isKindOfClass:[NSDictionary class]]) {
			NSDictionary *u = [vn[@"users"] isKindOfClass:[NSArray class]] ? [vn[@"users"] firstObject] : nil;
			NSMutableDictionary *ns = [NSMutableDictionary dictionary];
			if (vn[@"address"]) ns[@"address"] = vn[@"address"];
			if (vn[@"port"]) ns[@"port"] = vn[@"port"];
			if ([u isKindOfClass:[NSDictionary class]]) {
				if (u[@"id"]) ns[@"id"] = u[@"id"];
				if (u[@"encryption"]) ns[@"encryption"] = u[@"encryption"];
				if ([u[@"flow"] length] > 0) ns[@"flow"] = u[@"flow"];
				if (u[@"security"]) ns[@"security"] = u[@"security"];
				if (u[@"level"]) ns[@"level"] = u[@"level"];
			}
			NSMutableDictionary *no = [o mutableCopy];
			no[@"settings"] = ns;
			return no;
		}
	}
	return o;
}

static BOOL test_tcp_reachable(NSString *host, NSInteger port) {
	if (!host.length || port <= 0) return NO;
	struct addrinfo hints = {0}, *res = NULL;
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	char portbuf[16];
	snprintf(portbuf, sizeof(portbuf), "%ld", (long)port);
	if (getaddrinfo(host.UTF8String, portbuf, &hints, &res) != 0 || !res) return NO;
	BOOL ok = NO;
	for (struct addrinfo *p = res; p; p = p->ai_next) {
		int fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
		if (fd < 0) continue;
		fcntl(fd, F_SETFL, O_NONBLOCK);
		int rc = connect(fd, p->ai_addr, p->ai_addrlen);
		if (rc == 0) {
			ok = YES;
			close(fd);
			break;
		}
		if (errno == EINPROGRESS) {
			struct pollfd pfd = { .fd = fd, .events = POLLOUT };
			if (poll(&pfd, 1, 1200) > 0 && (pfd.revents & POLLOUT)) {
				int soerr = 0; socklen_t len = sizeof(soerr);
				if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len) == 0 && soerr == 0) {
					ok = YES;
					close(fd);
					break;
				}
			}
		}
		close(fd);
	}
	freeaddrinfo(res);
	return ok;
}

/* the whole-device tunnel: xray opens a utun, routes all IPv4 into it (two /1 halves, so the real
   default route stays for its own connections, which it binds to the Wi-Fi interface) and sends
   what comes out of it to the proxy outbound; sniffing gives it the domain of each connection */
static NSDictionary *tun_inbound(void) {
	return @{
		@"tag": @"tun-in",
		@"protocol": @"tun",
		@"settings": @{
			@"name": @"utun9",
			@"mtu": @1500,
			@"gateway": @[@"172.19.0.1/30"],
			@"autoSystemRoutingTable": @[@"0.0.0.0/1", @"128.0.0.0/1"],
			@"autoOutboundsInterface": @"auto"
		},
		@"sniffing": @{@"enabled": @YES, @"destOverride": @[@"http", @"tls", @"quic"]}
	};
}

static NSDictionary *tagged_proxy(NSDictionary *o) {
	NSMutableDictionary *m = [o mutableCopy];
	m[@"tag"] = @"proxy";
	return m;
}

static NSDictionary *tun_routing(void) {
	return @{
		@"domainStrategy": @"AsIs",
		@"rules": @[
			@{@"type": @"field", @"port": @"53", @"outboundTag": @"proxy"},
			@{@"type": @"field", @"ip": @[@"10.0.0.0/8", @"172.16.0.0/12", @"192.168.0.0/16", @"169.254.0.0/16", @"127.0.0.0/8", @"224.0.0.0/4"], @"outboundTag": @"direct"}
		]
	};
}

static NSData *build_xray_config_from_json_dict(NSDictionary *item, NSString **outErr) {
	NSArray *outs = item[@"outbounds"];
	if (![outs isKindOfClass:[NSArray class]] || outs.count == 0) {
		if (outErr) *outErr = @"No outbounds in JSON config";
		return nil;
	}
	NSMutableArray *candidates = [NSMutableArray array];
	for (id o in outs) {
		if ([o isKindOfClass:[NSDictionary class]]) {
			NSString *p = o[@"protocol"];
			if (p && ![p isEqualToString:@"freedom"] && ![p isEqualToString:@"blackhole"] && ![p isEqualToString:@"loopback"] && ![p isEqualToString:@"dns"]) {
				[candidates addObject:normalize_outbound(o)];
			}
		}
	}
	if (candidates.count == 0) {
		if (outErr) *outErr = @"No proxy outbounds in profile";
		return nil;
	}
	NSDictionary *picked = candidates.firstObject;
	for (NSDictionary *c in candidates) {
		NSDictionary *s = c[@"settings"];
		NSString *h = s[@"address"];
		NSInteger pt = [s[@"port"] integerValue];
		if (test_tcp_reachable(h, pt)) {
			picked = c;
			break;
		}
	}
	NSDictionary *cfg = @{
		@"log": @{@"loglevel": @"warning"},
		@"inbounds": @[
			tun_inbound(),
			@{
				@"tag": @"socks-in",
				@"port": @10808,
				@"listen": @"127.0.0.1",
				@"protocol": @"socks",
				@"settings": @{@"auth": @"noauth", @"udp": @YES}
			},
			@{
				@"tag": @"http-in",
				@"port": @10809,
				@"listen": @"127.0.0.1",
				@"protocol": @"http",
				@"settings": @{}
			}
		],
		@"outbounds": @[
			tagged_proxy(picked),
			@{@"protocol": @"freedom", @"tag": @"direct"}
		],
		@"routing": tun_routing()
	};
	return [NSJSONSerialization dataWithJSONObject:cfg options:NSJSONWritingPrettyPrinted error:nil];
}

static NSData *build_xray_config_from_text(NSString *text, NSString **outErr) {
	NSString *trimmed = [text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	if ([trimmed hasPrefix:@"{"]) {
		NSData *raw = [trimmed dataUsingEncoding:NSUTF8StringEncoding];
		id obj = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
		if (![obj isKindOfClass:[NSDictionary class]]) { if (outErr) *outErr = @"Invalid JSON config"; return nil; }
		if (obj[@"inbounds"] && obj[@"outbounds"]) return raw;
		return build_xray_config_from_json_dict(obj, outErr);
	}
	if ([trimmed hasPrefix:@"["]) {
		NSData *raw = [trimmed dataUsingEncoding:NSUTF8StringEncoding];
		id arr = [NSJSONSerialization JSONObjectWithData:raw options:0 error:nil];
		if ([arr isKindOfClass:[NSArray class]] && [arr count] > 0 && [[arr firstObject] isKindOfClass:[NSDictionary class]]) {
			return build_xray_config_from_json_dict([arr firstObject], outErr);
		}
	}

	NSArray<NSString *> *list = extract_uri_list(trimmed);
	NSString *chosen = list.firstObject;
	if (!chosen) {
		if (outErr) *outErr = @"No vless://, vmess://, trojan:// or ss:// link found.";
		return nil;
	}

	NSDictionary *outbound = outbound_from_uri(chosen, outErr);
	if (!outbound) return nil;

	NSDictionary *cfg = @{
		@"log": @{@"loglevel": @"warning"},
		@"inbounds": @[
			tun_inbound(),
			@{
				@"tag": @"socks-in",
				@"port": @10808,
				@"listen": @"127.0.0.1",
				@"protocol": @"socks",
				@"settings": @{@"auth": @"noauth", @"udp": @YES}
			},
			@{
				@"tag": @"http-in",
				@"port": @10809,
				@"listen": @"127.0.0.1",
				@"protocol": @"http",
				@"settings": @{}
			}
		],
		@"outbounds": @[
			tagged_proxy(outbound),
			@{@"protocol": @"freedom", @"tag": @"direct"}
		],
		@"routing": tun_routing()
	};
	return [NSJSONSerialization dataWithJSONObject:cfg options:NSJSONWritingPrettyPrinted error:nil];
}

@interface QRScannerViewController : UIViewController <AVCaptureMetadataOutputObjectsDelegate>
@property (nonatomic, copy) void (^onScan)(NSString *code);
@property (nonatomic, strong) AVCaptureSession *session;
@property (nonatomic, assign) BOOL done;
@end

@implementation QRScannerViewController
- (void)viewDidLoad {
	[super viewDidLoad];
	self.view.backgroundColor = [UIColor blackColor];
	self.title = @"Сканировать QR";
	self.navigationItem.leftBarButtonItem = [[UIBarButtonItem alloc] initWithBarButtonSystemItem:UIBarButtonSystemItemCancel target:self action:@selector(onCancel)];

	AVCaptureDevice *dev = [AVCaptureDevice defaultDeviceWithMediaType:AVMediaTypeVideo];
	AVCaptureDeviceInput *input = dev ? [AVCaptureDeviceInput deviceInputWithDevice:dev error:nil] : nil;
	if (!input) {
		UILabel *lbl = [[UILabel alloc] initWithFrame:self.view.bounds];
		lbl.text = @"Камера недоступна";
		lbl.textColor = [UIColor whiteColor];
		lbl.textAlignment = NSTextAlignmentCenter;
		lbl.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
		[self.view addSubview:lbl];
		return;
	}
	self.session = [[AVCaptureSession alloc] init];
	if ([self.session canAddInput:input]) [self.session addInput:input];
	AVCaptureMetadataOutput *out = [[AVCaptureMetadataOutput alloc] init];
	if ([self.session canAddOutput:out]) {
		[self.session addOutput:out];
		[out setMetadataObjectsDelegate:self queue:dispatch_get_main_queue()];
		if ([out.availableMetadataObjectTypes containsObject:AVMetadataObjectTypeQRCode]) {
			out.metadataObjectTypes = @[AVMetadataObjectTypeQRCode];
		}
	}
	AVCaptureVideoPreviewLayer *prev = [AVCaptureVideoPreviewLayer layerWithSession:self.session];
	prev.videoGravity = AVLayerVideoGravityResizeAspectFill;
	prev.frame = self.view.bounds;
	[self.view.layer addSublayer:prev];
	dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		[self.session startRunning];
	});
}
- (void)onCancel {
	[self.session stopRunning];
	[self dismissViewControllerAnimated:YES completion:nil];
}
- (void)captureOutput:(AVCaptureOutput *)output didOutputMetadataObjects:(NSArray<__kindof AVMetadataObject *> *)metadataObjects fromConnection:(AVCaptureConnection *)connection {
	if (self.done) return;
	for (AVMetadataObject *obj in metadataObjects) {
		if ([obj isKindOfClass:[AVMetadataMachineReadableCodeObject class]]) {
			NSString *val = ((AVMetadataMachineReadableCodeObject *)obj).stringValue;
			if (val.length > 0) {
				self.done = YES;
				[self.session stopRunning];
				[self dismissViewControllerAnimated:YES completion:^{
					if (self.onScan) self.onScan(val);
				}];
				return;
			}
		}
	}
}
@end

@interface VayuVPNViewController : UIViewController
@property (nonatomic, strong) UILabel *statusLabel;
@property (nonatomic, strong) UITextView *linkField;
@property (nonatomic, strong) UIButton *toggleBtn;
@property (nonatomic, strong) UITextView *logView;
@property (nonatomic, strong) NSTimer *timer;
@end

@implementation VayuVPNViewController

- (pid_t)currentXrayPID {
	if (![[NSFileManager defaultManager] fileExistsAtPath:kEnabledPath]) return 0;
	NSString *s = [NSString stringWithContentsOfFile:kPidPath encoding:NSUTF8StringEncoding error:nil];
	if (!s.length) return 0;
	pid_t pid = (pid_t)[s integerValue];
	if (pid > 1 && (kill(pid, 0) == 0 || errno == EPERM)) {
		return pid;
	}
	return 0;
}

- (void)viewDidLoad {
	[super viewDidLoad];
	self.title = @"VayuVPN";
	self.view.backgroundColor = [UIColor systemGroupedBackgroundColor];
	mkdir(kWorkDir.fileSystemRepresentation, 0755);

	UIScrollView *scroll = [[UIScrollView alloc] initWithFrame:self.view.bounds];
	scroll.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	[self.view addSubview:scroll];

	UIStackView *stack = [[UIStackView alloc] init];
	stack.axis = UILayoutConstraintAxisVertical;
	stack.spacing = 12;
	stack.translatesAutoresizingMaskIntoConstraints = NO;
	[scroll addSubview:stack];

	[NSLayoutConstraint activateConstraints:@[
		[stack.topAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.topAnchor constant:16],
		[stack.leadingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.leadingAnchor constant:16],
		[stack.trailingAnchor constraintEqualToAnchor:scroll.frameLayoutGuide.trailingAnchor constant:-16],
		[stack.bottomAnchor constraintEqualToAnchor:scroll.contentLayoutGuide.bottomAnchor constant:-20]
	]];

	self.statusLabel = [[UILabel alloc] init];
	self.statusLabel.numberOfLines = 0;
	self.statusLabel.font = [UIFont systemFontOfSize:15 weight:UIFontWeightSemibold];
	self.statusLabel.textAlignment = NSTextAlignmentCenter;
	[stack addArrangedSubview:self.statusLabel];

	UILabel *hint = [[UILabel alloc] init];
	hint.numberOfLines = 0;
	hint.font = [UIFont systemFontOfSize:13];
	hint.textColor = [UIColor secondaryLabelColor];
	hint.text = @"Вставь ссылку vless://, vmess://, trojan://, ss://, подписку https:// или JSON-конфиг:";
	[stack addArrangedSubview:hint];

	self.linkField = [[UITextView alloc] init];
	self.linkField.font = [UIFont monospacedSystemFontOfSize:12 weight:UIFontWeightRegular];
	self.linkField.layer.cornerRadius = 10;
	self.linkField.layer.borderWidth = 1;
	self.linkField.layer.borderColor = [UIColor separatorColor].CGColor;
	self.linkField.autocapitalizationType = UITextAutocapitalizationTypeNone;
	self.linkField.autocorrectionType = UITextAutocorrectionTypeNo;
	NSString *saved = [[NSUserDefaults standardUserDefaults] stringForKey:kPrefLinkKey];
	if (saved.length == 0 || [saved isEqualToString:kOldSubURL]) {
		saved = kDefaultSubURL;
		[[NSUserDefaults standardUserDefaults] setObject:saved forKey:kPrefLinkKey];
	}
	self.linkField.text = saved;
	[self.linkField.heightAnchor constraintEqualToConstant:110].active = YES;
	[stack addArrangedSubview:self.linkField];

	UIStackView *row1 = [[UIStackView alloc] init];
	row1.distribution = UIStackViewDistributionFillEqually;
	row1.spacing = 10;

	UIButton *pasteBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	[pasteBtn setTitle:@"Вставить" forState:UIControlStateNormal];
	pasteBtn.backgroundColor = [UIColor secondarySystemGroupedBackgroundColor];
	pasteBtn.layer.cornerRadius = 10;
	pasteBtn.titleLabel.font = [UIFont systemFontOfSize:16 weight:UIFontWeightMedium];
	[pasteBtn addTarget:self action:@selector(onPaste) forControlEvents:UIControlEventTouchUpInside];
	[pasteBtn.heightAnchor constraintEqualToConstant:44].active = YES;

	self.toggleBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	self.toggleBtn.layer.cornerRadius = 10;
	self.toggleBtn.titleLabel.font = [UIFont systemFontOfSize:16 weight:UIFontWeightBold];
	[self.toggleBtn setTitleColor:[UIColor whiteColor] forState:UIControlStateNormal];
	[self.toggleBtn addTarget:self action:@selector(onToggle) forControlEvents:UIControlEventTouchUpInside];
	[self.toggleBtn.heightAnchor constraintEqualToConstant:44].active = YES;

	UIButton *qrBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	[qrBtn setTitle:@"QR-код" forState:UIControlStateNormal];
	qrBtn.backgroundColor = [UIColor secondarySystemGroupedBackgroundColor];
	qrBtn.layer.cornerRadius = 10;
	qrBtn.titleLabel.font = [UIFont systemFontOfSize:15 weight:UIFontWeightMedium];
	[qrBtn addTarget:self action:@selector(onScanQR) forControlEvents:UIControlEventTouchUpInside];
	[qrBtn.heightAnchor constraintEqualToConstant:44].active = YES;

	[row1 addArrangedSubview:pasteBtn];
	[row1 addArrangedSubview:qrBtn];
	[row1 addArrangedSubview:self.toggleBtn];
	[stack addArrangedSubview:row1];

	UIButton *tgBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	[tgBtn setTitle:@"Применить прокси в Telegram (127.0.0.1:10808)" forState:UIControlStateNormal];
	tgBtn.backgroundColor = [UIColor secondarySystemGroupedBackgroundColor];
	tgBtn.layer.cornerRadius = 10;
	tgBtn.titleLabel.font = [UIFont systemFontOfSize:14 weight:UIFontWeightSemibold];
	[tgBtn addTarget:self action:@selector(onApplyTelegram) forControlEvents:UIControlEventTouchUpInside];
	[tgBtn.heightAnchor constraintEqualToConstant:42].active = YES;
	[stack addArrangedSubview:tgBtn];

	UIButton *wifiBtn = [UIButton buttonWithType:UIButtonTypeSystem];
	[wifiBtn setTitle:@"Скопировать HTTP-прокси (127.0.0.1:10809)" forState:UIControlStateNormal];
	wifiBtn.backgroundColor = [UIColor secondarySystemGroupedBackgroundColor];
	wifiBtn.layer.cornerRadius = 10;
	wifiBtn.titleLabel.font = [UIFont systemFontOfSize:14 weight:UIFontWeightMedium];
	[wifiBtn addTarget:self action:@selector(onCopyHTTP) forControlEvents:UIControlEventTouchUpInside];
	[wifiBtn.heightAnchor constraintEqualToConstant:40].active = YES;
	[stack addArrangedSubview:wifiBtn];

	self.logView = [[UITextView alloc] init];
	self.logView.editable = NO;
	self.logView.font = [UIFont monospacedSystemFontOfSize:11 weight:UIFontWeightRegular];
	self.logView.backgroundColor = [UIColor secondarySystemGroupedBackgroundColor];
	self.logView.layer.cornerRadius = 10;
	[self.logView.heightAnchor constraintEqualToConstant:160].active = YES;
	[stack addArrangedSubview:self.logView];

	UITapGestureRecognizer *tap = [[UITapGestureRecognizer alloc] initWithTarget:self.view action:@selector(endEditing:)];
	tap.cancelsTouchesInView = NO;
	[self.view addGestureRecognizer:tap];

	[self refreshStatus];
	self.timer = [NSTimer scheduledTimerWithTimeInterval:1.5 target:self selector:@selector(refreshStatus) userInfo:nil repeats:YES];
}

- (void)refreshStatus {
	pid_t pid = [self currentXrayPID];
	if (pid > 0) {
		self.statusLabel.text = [NSString stringWithFormat:@"Работает (PID %d)\nSOCKS5: 127.0.0.1:10808  |  HTTP: 127.0.0.1:10809", pid];
		self.statusLabel.textColor = [UIColor systemGreenColor];
		[self.toggleBtn setTitle:@"Отключить" forState:UIControlStateNormal];
		self.toggleBtn.backgroundColor = [UIColor systemRedColor];
	} else {
		self.statusLabel.text = @"Отключено";
		self.statusLabel.textColor = [UIColor systemOrangeColor];
		[self.toggleBtn setTitle:@"Подключить" forState:UIControlStateNormal];
		self.toggleBtn.backgroundColor = [UIColor systemBlueColor];
	}
	NSString *logText = [NSString stringWithContentsOfFile:kLogPath encoding:NSUTF8StringEncoding error:nil];
	if (logText.length > 4000) {
		logText = [logText substringFromIndex:logText.length - 4000];
	}
	self.logView.text = logText ?: @"Лог пуст.";
}

- (void)showAlert:(NSString *)title msg:(NSString *)msg {
	UIAlertController *a = [UIAlertController alertControllerWithTitle:title message:msg preferredStyle:UIAlertControllerStyleAlert];
	[a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
	[self presentViewController:a animated:YES completion:nil];
}

- (void)onPaste {
	NSString *s = [UIPasteboard generalPasteboard].string;
	if (s.length) {
		self.linkField.text = s;
	}
}

- (void)onScanQR {
	QRScannerViewController *vc = [[QRScannerViewController alloc] init];
	__weak typeof(self) weakSelf = self;
	vc.onScan = ^(NSString *code) {
		weakSelf.linkField.text = code;
		[[NSUserDefaults standardUserDefaults] setObject:code forKey:kPrefLinkKey];
	};
	UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:vc];
	[self presentViewController:nav animated:YES completion:nil];
}

- (void)onApplyTelegram {
	NSURL *u = [NSURL URLWithString:@"tg://socks?server=127.0.0.1&port=10808"];
	[[UIApplication sharedApplication] openURL:u options:@{} completionHandler:nil];
}

- (void)onCopyHTTP {
	[UIPasteboard generalPasteboard].string = @"127.0.0.1";
	[self showAlert:@"Скопировано" msg:@"Адрес 127.0.0.1 скопирован. В Настройки → Wi-Fi → (i) → Настройка прокси выбери «Вручную»: Сервер 127.0.0.1, Порт 10809."];
}

- (void)onToggle {
	[self.view endEditing:YES];
	pid_t pid = [self currentXrayPID];
	if (pid > 0 || [[NSFileManager defaultManager] fileExistsAtPath:kEnabledPath]) {
		[[NSFileManager defaultManager] removeItemAtPath:kEnabledPath error:nil];
		[self refreshStatus];
		return;
	}

	NSString *raw = [self.linkField.text stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
	if (!raw.length) {
		[self showAlert:@"Ошибка" msg:@"Вставь ссылку VPN или подписку."];
		return;
	}
	[[NSUserDefaults standardUserDefaults] setObject:raw forKey:kPrefLinkKey];

	if ([raw hasPrefix:@"http://"] || [raw hasPrefix:@"https://"]) {
		NSURL *subURL = [NSURL URLWithString:raw];
		if (!subURL) {
			[self showAlert:@"Ошибка" msg:@"Некорректный URL подписки."];
			return;
		}
		self.toggleBtn.enabled = NO;
		NSMutableURLRequest *req = [NSMutableURLRequest requestWithURL:subURL];
		[req setValue:@"v2rayNG/1.8.5" forHTTPHeaderField:@"User-Agent"];
		[[[NSURLSession sharedSession] dataTaskWithRequest:req completionHandler:^(NSData *data, NSURLResponse *resp, NSError *err) {
			dispatch_async(dispatch_get_main_queue(), ^{
				self.toggleBtn.enabled = YES;
				if (err || !data.length) {
					[self showAlert:@"Ошибка подписки" msg:err.localizedDescription ?: @"Пустой ответ"];
					return;
				}
				NSString *body = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
				NSString *t = [body stringByTrimmingCharactersInSet:[NSCharacterSet whitespaceAndNewlineCharacterSet]];
				if ([t hasPrefix:@"["]) {
					id arr = [NSJSONSerialization JSONObjectWithData:[t dataUsingEncoding:NSUTF8StringEncoding] options:0 error:nil];
					if ([arr isKindOfClass:[NSArray class]] && [arr count] > 1) {
						UIAlertController *sheet = [UIAlertController alertControllerWithTitle:@"Выбери сервер"
						                                                               message:[NSString stringWithFormat:@"Найдено серверов: %lu", (unsigned long)[arr count]]
						                                                        preferredStyle:UIAlertControllerStyleActionSheet];
						NSUInteger lim = MIN([arr count], (NSUInteger)12);
						for (NSUInteger i = 0; i < lim; i++) {
							id item = arr[i];
							if (![item isKindOfClass:[NSDictionary class]]) continue;
							NSString *rem = item[@"remarks"] ?: [NSString stringWithFormat:@"Сервер %lu", (unsigned long)(i + 1)];
							[sheet addAction:[UIAlertAction actionWithTitle:rem style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
								NSString *jerr = nil;
								NSData *cfg = build_xray_config_from_json_dict(item, &jerr);
								if (cfg) {
									NSString *jstr = [[NSString alloc] initWithData:cfg encoding:NSUTF8StringEncoding];
									[self startXrayWithText:jstr];
								} else {
									[self showAlert:@"Ошибка" msg:jerr ?: @"Ошибка профиля"];
								}
							}]];
						}
						[sheet addAction:[UIAlertAction actionWithTitle:@"Отмена" style:UIAlertActionStyleCancel handler:nil]];
						[self presentViewController:sheet animated:YES completion:nil];
						return;
					}
				}
				NSArray<NSString *> *uris = extract_uri_list(body);
				if (uris.count > 1) {
					UIAlertController *sheet = [UIAlertController alertControllerWithTitle:@"Выбери сервер"
					                                                               message:[NSString stringWithFormat:@"Найдено серверов: %lu", (unsigned long)uris.count]
					                                                        preferredStyle:UIAlertControllerStyleActionSheet];
					NSUInteger lim = MIN(uris.count, (NSUInteger)12);
					for (NSUInteger i = 0; i < lim; i++) {
						NSString *u = uris[i];
						[sheet addAction:[UIAlertAction actionWithTitle:display_name_for_uri(u) style:UIAlertActionStyleDefault handler:^(UIAlertAction *a) {
							[self startXrayWithText:u];
						}]];
					}
					[sheet addAction:[UIAlertAction actionWithTitle:@"Отмена" style:UIAlertActionStyleCancel handler:nil]];
					[self presentViewController:sheet animated:YES completion:nil];
					return;
				}
				[self startXrayWithText:body];
			});
		}] resume];
		return;
	}

	[self startXrayWithText:raw];
}

- (void)startXrayWithText:(NSString *)text {
	self.toggleBtn.enabled = NO;
	self.statusLabel.text = @"Подбор живого сервера...";
	self.statusLabel.textColor = [UIColor systemYellowColor];
	dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
		NSString *err = nil;
		NSData *cfgData = build_xray_config_from_text(text, &err);
		dispatch_async(dispatch_get_main_queue(), ^{
			self.toggleBtn.enabled = YES;
			if (!cfgData) {
				[self showAlert:@"Ошибка конфига" msg:err ?: @"Не удалось разобрать ссылку"];
				[self refreshStatus];
				return;
			}
			if (![cfgData writeToFile:kConfigPath atomically:YES]) {
				[self showAlert:@"Ошибка" msg:@"Не удалось записать config.json"];
				[self refreshStatus];
				return;
			}
			[@"1\n" writeToFile:kEnabledPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
			[@"1\n" writeToFile:kReloadPath atomically:YES encoding:NSUTF8StringEncoding error:nil];
			[self refreshStatus];
			dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(1.0 * NSEC_PER_SEC)), dispatch_get_main_queue(), ^{
				[self refreshStatus];
			});
		});
	});
}

@end

@interface AppDelegate : UIResponder <UIApplicationDelegate>
@property (nonatomic, strong) UIWindow *window;
@end

@implementation AppDelegate
- (BOOL)application:(UIApplication *)application didFinishLaunchingWithOptions:(NSDictionary *)launchOptions {
	self.window = [[UIWindow alloc] initWithFrame:[UIScreen mainScreen].bounds];
	UINavigationController *nav = [[UINavigationController alloc] initWithRootViewController:[[VayuVPNViewController alloc] init]];
	self.window.rootViewController = nav;
	[self.window makeKeyAndVisible];
	return YES;
}
@end

int main(int argc, char *argv[]) {
	@autoreleasepool {
		return UIApplicationMain(argc, argv, nil, NSStringFromClass([AppDelegate class]));
	}
}
