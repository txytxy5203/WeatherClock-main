#ifndef __WIFI_H__
#define __WIFI_H__

// wifi的 id 和 密码   自己配置
#define APP_VERSION "v1.0"
#define WIFI_SSID   "txy"
#define WIFI_PASSWD "66666666"

void wifi_init(void);
void wifi_wait_connect(void);


#endif /* __WIFI_H__ */
