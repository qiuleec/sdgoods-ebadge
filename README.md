[![中文](https://img.shields.io/badge/lang-中文-red)](README.md) [![English](https://img.shields.io/badge/lang-English-blue)](README_EN.md)

# 电子吧唧 · EBADGE

> 谷仓次元屏（谷仓电子徽章）上的「电子吧唧」应用：**设备自己开热点，手机浏览器打开网页传图，屏上自动轮播**。不依赖任何 App、不依赖云端。

[![平台层: Apache-2.0](https://img.shields.io/badge/platform-Apache--2.0-blue.svg)](LICENSE)
[![应用层: Apache-2.0](https://img.shields.io/badge/apps-Apache--2.0-blue.svg)](LICENSING.md)

---

## 这是什么

官方的电子吧唧要靠蓝牙绑定 + 微信小程序 + 云端，且传输协议是私有的。这个应用换了一条更简单的路：**设备当热点、手机当遥控器**——手机连上设备热点，浏览器打开一个页面，选图上传，屏上立刻显示并自动轮播。

| 屏上显示（图片 / GIF 自动轮播） | 点一下屏幕显示设备地址 / 当前 IP |
|---|---|
| ![屏上显示](screenshot/app-poster.jpg) | ![设备 IP](screenshot/app-ip.jpg) |

手机端网页长这样（在手机上打开 `http://192.168.4.1/`）：顶部是上传区（点选或拖拽，支持多选），中间「传图方式」可以填 SSID/密码让设备连上同一个路由器，底部「已在徽章里」是已上传图片的缩略图网格 + 删除按钮 + 轮播间隔下拉。

支持**静态图片**与 **GIF 动图**，最多 32 张，单张上限 4 MB（appdata 共 16 MB）。

---

## 怎么用

### 1. 打开传图服务

进应用后**轻点屏幕任意处**（< 600 ms）→ 底部出现浮层：

```
JOIN WIFI
SDGOODS-BADGE-A1B2

OPEN
http://192.168.4.1/
```

热点名是 `SDGOODS-BADGE-` 加 MAC 末 4 位，密码固定 **`sdgoods8`**。

### 2. 手机传图

手机连上这个热点，浏览器打开 `http://192.168.4.1/`，点「点此选择图片」多选上传即可（也支持拖拽）。页面会显示已上传图片的缩略图、删除按钮、轮播间隔下拉（不自动切 / 3 / 5 / 10 / 30 / 60 秒）。

### 3. 让设备连上家里 / 办公室的路由器（可选，但推荐）

网页里有「连同一个 Wi-Fi」一栏：填 SSID 与密码 → 设备在保留热点的同时连上路由器（APSTA），拿到 IP 后**屏幕底部浮层会显示设备在局域网里的地址**，例如 `DEVICE IP / http://192.168.0.132/`。之后手机只要和徽章在同一个 Wi-Fi 下，**不用切热点**也能传图。

设备本来就跟着启动器连过路由器，所以本应用**优先沿用系统里已有的 Wi-Fi 凭据**（`esp_wifi_get_config(WIFI_IF_STA)`），只有在系统也没配过时才用自己存的一份；屏幕上的地址也不是只等一次 `IP_EVENT_STA_GOT_IP`——事件可能在应用启动前就发完了，所以每帧都从 netif 读一次当前 IP。

### 手势一览

| 手势 | 效果 |
|---|---|
| 轻点屏幕（< 600 ms） | 开 / 关传图服务；服务已开着时把地址浮层重新亮出来（5 秒后自隐） |
| 左右滑动（≥ 30 px） | 上一张 / 下一张（按住瞬间就翻，不等松手） |
| 长按 1.2 秒 | 退出应用（多应用模式回启动器） |
| 屏幕顶部 55 px 内下滑 | 交给平台控制中心（音量 / 亮度 / 电池 / 关于 / 关机） |
| 电源键（短按一次） | 地址浮层亮着 → 只收浮层，应用不动；否则退出应用 |

---

## HTTP 接口

设备上跑的是标准 `esp_http_server`，端口 80。网页用到的接口：

| 方法与路径 | 用途 |
|---|---|
| `GET /` | 内嵌网页（约 13 KB，含全部 CSS/JS，无外部依赖） |
| `GET /list` | `{"interval":5,"files":[{"name":"...","gif":false,"raw":true}]}`（`Cache-Control: no-store`） |
| `POST /upload?name=<文件名>` | **原始字节体**上传（不是 multipart），设备流式写盘 |
| `POST /delete?name=<文件名>` | 删除；文件不存在返回 404 |
| `POST /interval?sec=<秒>` | 设置轮播间隔 |
| `GET /img?name=<文件名>` | 取回原图（网页缩略图用；`.bin` 由前端按 4 字节头解析） |
| `GET/POST /wifi` | 读写路由器配置（网页「连同一个 Wi-Fi」用） |

---

## 为什么屏上是 `.bin` 而不是 JPG/PNG

LVGL 每次 `lv_img_set_src()` 都会在 **LVGL 线程里整幅解码** PNG。360×360 的图在真机上实测单张要 **200 ms ~ 2 秒**，翻页像卡死。所以网页在上传前就把非 GIF 图转成 **LVGL 原生 raw565**：

- 4 字节头：`cf | w << 10 | h << 21`，其中 `cf = 4`（`LV_IMG_CF_TRUE_COLOR`）
- 像素：360×360 画布（内容按下面规则缩放居中），RGB565，**按 `lv_color_t` 的内存布局**写（本工程 `CONFIG_LV_COLOR_16_SWAP=y`，绿色是 6 位：`b0 = (g>>5)&7 | ((r>>3)&31)<<3`，`b1 = (b>>3)&31 | ((g>>2)&7)<<5`）
- **按圆屏贴合缩放**（屏是 360×360 圆形，四角会被圆边切掉）：`k = 360 / sqrt(w² + h²)`，让图像对角线等于屏直径、四角正好落在圆内，居中补黑边。方形图最大 254×254。不这么做的话方形铺满 360 会把四角切掉一大块，与图片本身分辨率无关
- 不走 LVGL 的 zoom transform 分支（对 raw565 真机画不出来，会整屏黑）
- 带 4×4 Bayer 有序抖动，压掉 16 位色的色带

改完之后翻页耗时从 1~2 秒降到 **18~233 ms**（多为 60~190 ms），设备端零解码。

GIF 同样受 16 位色限制，但**不在设备上在线解码**：上传后设备会把它转成自己的 `.banim`（每一帧预先按上面的圆屏贴合尺寸缩好、RGB565 连续存放），播放在 PSRAM 里翻指针，零解码。

`POST /upload` 收到 `.gif` 后**不显示**，先转 `.banim`（屏上 `CONVERTING ANIMATION...`），转完自动替换并删掉原 `.gif`。所以传完要等几秒才动，换来的是全程流畅。

为什么必须这么做（真机实测）：LVGL 的 `lv_gif` 是逐帧在线解 LZW 的，一张 540×569 / 20 帧的动图**每帧要 397 ms**（日志 `lvgl jank: gap=400ms self=397ms`）。一帧就占满整个 UI 线程，于是同时出现三个症状：动图只有约 2 fps、顶部/底部手势失灵、自动轮播也停住。转成 `.banim` 后每帧只剩一次整屏重绘（约 15 ms），播放期 jank 日志为 0 行。

转换在**后台任务**里做。这块 flash 写 FAT 约 70 KB/s，所以：

- 帧按**贴合圆屏的尺寸**存（不是 360×360 画布），方形图 254×254 = 129 KB/帧；6 帧、120 ms/帧的动图实测 **11.5 秒**转完
- 帧数上限 **10 帧**（约 1.3~2.6 MB）：写 flash 期间 cache 关闭，再多会明显卡
- 循环 GIF 按实际帧数截断（gifdec 对 loop 会无限出帧，只按上限截会把 6 帧图存成 10 帧）

静态 `.bin` 在显示时会一次性读进 PSRAM 缓冲（`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`），而不是让 LVGL 文件解码器每帧重读 259 KB——后者会让每次重绘 200 ms+，还会长期占着 FatFs 锁把上传饿死。

网页上的缩略图走 `GET /thumb?name=`：设备读第 0 帧、缩到 132×132、用 jpegenc 编成 JPEG（约 4 KB / 0.4 秒），不下载整份文件（大动图 2.5 MB，单线程 httpd 排队必然拖死）。

---

## 硬件与运行环境

| 项 | 要求 |
|---|---|
| 设备 | 谷仓电子徽章（ESP32-S3-R8 + 8MB PSRAM + 32MB Flash + 360×360 圆屏 + CST816 触摸） |
| ESP-IDF | **v5.5.x**（本工程在 v5.5.4 上验证） |
| 目标芯片 | `esp32s3` |
| 依赖组件 | `esp_http_server`、`fatfs`、`esp_wifi`、`bt` |
| 数据目录 | `/appdata/EBADGE/badge/`（app_id 动态取自 `esp_app_get_description()->project_name`，**不要写死**） |
| 屏上文案 | 全部 ASCII（子集字体只有 14/16 号，大字号中文会缺字） |

---

## 编译与烧录

先按 [`docs/ENVIRONMENT.md`](docs/ENVIRONMENT.md) 配好环境（Python ≥ 3.8、ESP-IDF 5.5.x），然后：

```bash
python tools/check_env.py            # 环境自检
tools/build.sh                       # 编译（默认 build_pub）
tools/build.sh -B build_ebadge       # 换构建目录
tools/build.sh flash                 # 编译 + 烧录
tools/pack_app.py -i build_ebadge/EBADGE.bin -o dist   # 打包成可上架的纯应用镜像
```

**Windows 备注**：`gen_app_info.py` 由 ninja 用裸 `python3` 调用，Windows 上容易被 Microsoft Store 占位符劫持；把真实 Python 放 PATH 首位，或在构建目录放一个 `python3.cmd` 转发到真实解释器并把该目录加进 PATH。

烧录只写应用分区：

```bash
python -m esptool --chip esp32s3 -p <串口> -b 115200 \
  --before default_reset --after hard_reset write_flash \
  0x0 platform/prebuilt/bootloader.bin \
  0x8000 platform/prebuilt/partition-table.bin \
  0x10000 build_ebadge/EBADGE.bin
```

> ⚠️ **打开串口会让设备复位回首页**。任何真机自动化（发键 → 起热点 → HTTP → 截屏）必须在**同一个进程、同一次串口连接**里完成。

---

## 发布到固件市场

谷仓开放平台（https://sdgoods.ai）的市场条目用开发者令牌 `sdg_` 直推单应用包：

```bash
export SDGOODS_API_BASE=https://sdgoods.ai/api
python tools/sdgoods_publish.py set-token "sdg_你的令牌"   # 只需一次，存在 ~/.sdgoods/

# ⚠️ 必须用 tools/pub.py 而不是直接跑 sdgoods_publish.py（原因见下）
python tools/pub.py mcp-whoami                             # 核对令牌账号
python tools/pub.py mcp-firmwares                          # 看自己已上架的记录
python tools/pub.py mcp-update <id> --file dist/EBADGE_app.bin --version 1.0.3
python tools/pub.py mcp-upload --file dist/EBADGE_app.bin \
    --name "电子吧唧 · 传图版" --category tool --version 1.0.0 \
    --desc-zh "..." --shots shot1.jpg shot2.jpg
```

**为什么要 `tools/pub.py`**：平台前面的 Cloudflare 会按 User-Agent 封掉 Python `urllib` 的默认签名，直接跑 `sdgoods_publish.py` 会拿到

```
HTTP 403 {"title":"Error 1010: Access denied",
          "error_name":"browser_signature_banned"}
```

看着像令牌失效，其实换个 UA 立刻 200。`tools/pub.py` 只做两件事：给 `urllib.request.Request` 补一个正常 UA，然后原样调用 `sdgoods_publish.py` 的 `main()`，参数完全一致。它不改上游脚本本身，升级不会冲突。

⚠️ **名称不要叫「电子吧唧」**：官方固件（`cyb_2`）占用了这个名字，第三方同名记录虽然能过审、状态也是 `published`，但平台会把 `visible` 置为 `false`，市场前台搜不到。用「电子吧唧 · 传图版」这类不重名的写法才可见。

另外两条实测经验：`mcp-submit` 对刚 `mcp-update` 过的记录会报「该固件已在审核队列中」——这是正常的，update 已经把它送回审核了；`mcp-download`（防砖核对刷机清单）在记录还处于审核中时返回 404。

---

## 目录结构

```
main/apps/
├── ui_badge.c        # ★ 界面：整屏显示、动图/静图、手势状态机、地址浮层
├── badge_anim.c      # GIF → .banim 转换 + 零解码播放（缓存 / 后台预热）
├── badge_httpd.c     # ★ 热点 + esp_http_server + 内嵌网页（含前端转码 JS）
├── badge_store.c     # ★ 媒体仓库：FATFS 流式写、NVS 单调序号、自注册 LVGL 文件驱动
├── apps_registry.c   # 应用注册 + 电源键「一级返回」钩子
└── app_template.c    # 新应用模板
components/                 # 平台层（驱动/LVGL/触摸/音频/外壳/字体，勿改）
components/sdgoods_launcher/# 平台层（启动器 + 控制中心，勿改）
platform/                   # ★ 平台托管：分区表与预编译引导层
tools/                      # check_env / build / screenshot_recv / pack_app ...
```

---

## 实现要点

- **自注册 LVGL 文件驱动**：`sdkconfig` 里 `LV_USE_FS_FATFS/STDIO/POSIX` 全关，改 sdkconfig 会牵动平台配置，所以 `badge_store.c` 在运行时注册了一个字母为 `S` 的驱动（`lv_fs_drv_register`），LVGL 看到 `S:/appdata/...` 就能直接读。**`cache_size` 必须是 512 而不是 0**：LVGL 的 gifdec 逐字节 `lv_fs_read`，不缓存的话每字节都要过 VFS+FATFS，实测 80 ms/帧。
- **NVS 单调序号**：文件名前缀不用开机秒数（重启归零会让新图排到旧图前面），改用 NVS 里的自增序号，开机时扫目录把序号推到「已有最大值 + 1」。
- **上传后立刻显示**：`ui_badge_poll()` 用「上一次**画出来**的数量」`s_known_count` 作基准，不能比较 rescan 前后的数量差——`badge_store_writer_close()` 内部已经 rescan 过一次。
- **起热点不阻塞 UI**：`badge_httpd_start()` 同步跑要 1.0~1.4 秒，所以放进独立 FreeRTOS 任务，完成后 `sdgoods_lvgl_post()` 回 LVGL 线程。否则表现是「点击只有第一次生效、而且等 1~2 秒」。
- **传输速度**：AP 固定信道会和 STA 抢射频，实测只有 8~14 KB/s。改成 `wc.ap.channel = 0`（跟随 STA）+ `esp_wifi_set_ps(WIFI_PS_NONE)` 后，259 KB 从 18.5 秒降到 3.56 秒（约 71 KB/s）。
- **手势**：不用 LVGL 事件回调（真实手指快速一划只有 1~3 个采样点，事件路径随速度变化，时灵时不灵），改成在 `ui_badge_poll()` 里轮询 `sdgoods_touch_get_state()` / `sdgoods_touch_get_point()`，自己维护按下→移动→松手。起点在顶部 55 px 内的整段丢弃，留给控制中心。
- **禁缓存**：`GET /list` 与 `GET /img` 都带 `Cache-Control: no-store`。否则网页删图后仍显示旧列表，看起来像「删不掉」。

---

## 与上游基工程的关系

本工程由 [SDGOODS/SDGOODS-ESP32S3](https://github.com/SDGOODS/SDGOODS-ESP32S3)（v1.0.49，commit `dae4676`）用 `tools/new_app_project.py --no-trim` 派生为**单应用工程**：开机直入电子吧唧，没有主页 / 演示 / 启动台。保留 Wi-Fi / BLE 与中文字库（吧唧要开热点）。平台层（`components/`、`platform/`）保持原样，改动集中在 `main/`。

派生后本工程新增 / 修改的部分：

- 新增 `main/apps/ui_badge.c/.h`、`badge_httpd.c/.h`、`badge_store.c/.h`
- `main/CMakeLists.txt`：SRCS 挂三个文件，REQUIRES 加 `esp_http_server` / `fatfs`
- `main/apps/apps_registry.c`：注册电子吧唧为唯一应用，并**补回电源键「一级返回」钩子**（`sdgoods_set_power_short_handler`）——派生工程默认不带这个钩子，缺了会「按一下电源键就退出并熄屏」
- `ui_badge_close()` 在多应用模式下走 `sdgoods_multi_app_exit_to_launcher()`，不再原地打转

---

## 许可证与商标

平台层与应用层统一以 **Apache-2.0** 发布：商业 / 非商业均免费，可修改、可闭源分发（见 [LICENSE](LICENSE)、[LICENSING.md](LICENSING.md)）。

> [!IMPORTANT]
> 代码许可**不含商标**。`SDGOODS`、谷仓、谷仓次元屏等名称与标识不在授权范围内（见 [TRADEMARK.md](TRADEMARK.md)）。

第三方组件与字体归属见 [NOTICE](NOTICE)。

---

## 致谢

- [LVGL](https://lvgl.io/) · [ESP-IDF](https://github.com/espressif/esp-idf) · [Noto Sans SC](https://github.com/notofonts/noto-cjk) · [Source Han Sans](https://github.com/adobe-fonts/source-han-sans) · [gifdec](https://github.com/lecram/gifdec)
- 基工程：[SDGOODS/SDGOODS-ESP32S3](https://github.com/SDGOODS/SDGOODS-ESP32S3)（© 深圳希德创新网络有限公司）