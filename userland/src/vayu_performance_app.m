#import <UIKit/UIKit.h>
#include <sys/sysctl.h>
#include <errno.h>
#include <string.h>

@interface PerformanceController : UITableViewController
@property(nonatomic) NSInteger mode;
@property(nonatomic) NSInteger target;
@end
@implementation PerformanceController
- (void)refresh {
    int value; size_t n=sizeof(value);
    self.mode=sysctlbyname("kern.vayu_performance",&value,&n,NULL,0)==0?value:-1;
    n=sizeof(value);
    self.target=sysctlbyname("kern.vayu_thermal_target",&value,&n,NULL,0)==0?value:-1;
    [self.tableView reloadData];
}
- (void)viewDidLoad { [super viewDidLoad]; self.title=@"Производительность"; [self refresh]; }
- (void)viewWillAppear:(BOOL)animated { [super viewWillAppear:animated]; [self refresh]; }
- (NSInteger)numberOfSectionsInTableView:(UITableView*)t { return 2; }
- (NSInteger)tableView:(UITableView*)t numberOfRowsInSection:(NSInteger)s { return 3; }
- (NSString*)tableView:(UITableView*)t titleForHeaderInSection:(NSInteger)s { return s==0?@"Режим":@"Начало ограничения CPU и GPU"; }
- (UITableViewCell*)tableView:(UITableView*)t cellForRowAtIndexPath:(NSIndexPath*)p {
    UITableViewCell *c=[[UITableViewCell alloc] initWithStyle:UITableViewCellStyleSubtitle reuseIdentifier:nil];
    if(p.section==0) {
        c.textLabel.text=@[@"Эко",@"Баланс",@"Максимальная плавность"][p.row];
        c.detailTextLabel.text=@[@"Ограничение частот и снижение при простое",@"Частоты по нагрузке",@"Ускорение при касании, экономия при простое"][p.row];
        c.accessoryType=self.mode==p.row?UITableViewCellAccessoryCheckmark:UITableViewCellAccessoryNone;
    } else {
        NSInteger target=60+p.row*5;
        c.textLabel.text=[NSString stringWithFormat:@"%ld °C",(long)target];
        c.detailTextLabel.text=@[@"Раньше снижает частоты",@"По умолчанию",@"Дольше держит высокие частоты"][p.row];
        c.accessoryType=self.target==target?UITableViewCellAccessoryCheckmark:UITableViewCellAccessoryNone;
    }
    c.detailTextLabel.numberOfLines=0;
    return c;
}
- (NSString*)tableView:(UITableView*)t titleForFooterInSection:(NSInteger)s {
    return s==0?@"При выключении экрана CPU и GPU снижают частоты. Аппаратный глубокий сон пока не поддерживается.":@"Порог относится к датчику кристалла CPU, а не корпусу. Это начало снижения частот, а не гарантия температуры. Возврат после охлаждения на 5 °C. Сильное ограничение при 75 °C и защита PMIC действуют всегда. После перезагрузки настройки сбрасываются.";
}
- (void)tableView:(UITableView*)t didSelectRowAtIndexPath:(NSIndexPath*)p {
    int value=p.section==0?(int)p.row:60+(int)p.row*5;
    const char *name=p.section==0?"kern.vayu_performance":"kern.vayu_thermal_target";
    if(sysctlbyname(name,NULL,NULL,&value,sizeof(value))!=0) {
        UIAlertController *a=[UIAlertController alertControllerWithTitle:@"Настройка не применена" message:[NSString stringWithUTF8String:strerror(errno)] preferredStyle:UIAlertControllerStyleAlert];
        [a addAction:[UIAlertAction actionWithTitle:@"OK" style:UIAlertActionStyleDefault handler:nil]];
        [self presentViewController:a animated:YES completion:nil];
    }
    [self refresh]; [t deselectRowAtIndexPath:p animated:YES];
}
@end
@interface PerformanceApp : UIResponder<UIApplicationDelegate>
@property(nonatomic,strong) UIWindow *window;
@end
@implementation PerformanceApp
- (BOOL)application:(UIApplication*)app didFinishLaunchingWithOptions:(NSDictionary*)opts {
    self.window=[[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    self.window.rootViewController=[[UINavigationController alloc] initWithRootViewController:[[PerformanceController alloc] initWithStyle:UITableViewStyleInsetGrouped]];
    [self.window makeKeyAndVisible]; return YES;
}
@end
int main(int argc,char **argv) { @autoreleasepool { return UIApplicationMain(argc,argv,nil,NSStringFromClass(PerformanceApp.class)); } }
