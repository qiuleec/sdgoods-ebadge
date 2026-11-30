/*
 * 谷仓共创计划 · 谷仓 SDGOODS 开放平台基础工程
 * 应用层示例
 * https://github.com/SDGOODS/SDGOODS-ESP32S3
 *
 * Copyright (c) 2026 深圳希德创新网络有限公司 (SDGOODS)
 * SPDX-License-Identifier: Apache-2.0
 *
 * 本文件属于应用层，以 Apache-2.0 发布：可自由商用、可闭源分发，
 * 只需保留本声明并携带 NOTICE 文件。详见 LICENSING.md。
 */

/*
 * badge_httpd.c —— 手机传图：设备开热点 + 内嵌网页 + HTTP 上传接口
 *
 * 为什么这么做（对齐官方电子吧唧的做法，但不用微信小程序）：
 *   官方固件里手机传图的**数据面**就是「设备开 AP 192.168.4.1 + WebSocket 推字节」，
 *   蓝牙只负责把设备切换到热点模式。那套蓝牙私有协议要先在云端绑定、再做 challenge
 *   应答鉴权，密钥在二进制里，官方一改版本就失效。
 *   所以这里直接跳过蓝牙，用同样的「热点 + 网页」形态：手机连 SDGOODS-BADGE-xxxx，
 *   浏览器打开 http://192.168.4.1/ 选图上传即可。不装 App、不依赖云端。
 *
 * 传输格式：
 *   POST /upload?name=<文件名>   原始字节体（application/octet-stream）
 *   GET  /list                   {"interval":5,"files":[{"name":..,"gif":bool}]}
 *   POST /delete?name=<文件名>
 *   POST /interval?sec=<秒>
 *   GET  /img?name=<文件名>      读取原图（网页缩略图用）
 *
 * 为什么上传不用 multipart/form-data：设备端解析 multipart 要维护跨 chunk 的边界状态机，
 * 大文件时很容易写错。网页侧用 XHR 直接把 File 当请求体发（浏览器会自动带
 * Content-Length），设备端只需按 content_len 流式落盘，代码短且没有半包问题。
 */

#include "badge_httpd.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_wifi_default.h"
#include "esp_http_server.h"
#include "nvs.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "badge_anim.h"     /* GIF 上传后转成 .banim：设备端不做在线解码 */
#include "badge_store.h"
#include "esp_heap_caps.h"
#include "sdgoods_jpeg.h"    /* 缩略图：设备端把 RGB565 编成 JPEG（约 4KB） */
#include "sdgoods_wifi.h"

static const char *TAG = "badge_httpd";

#define AP_SSID_PREFIX "SDGOODS-BADGE"
#define UPLOAD_CHUNK   4096

/* STA（连家里路由器）凭据存 NVS：配一次，之后开机自动连。
 * 与 badge_store 共用 "badge" 命名空间（不同 key，互不干扰）。 */
#define NVS_NS       "badge"
#define NVS_KEY_SSID "sta_ssid"
#define NVS_KEY_PASS "sta_pass"

/* STA 状态机：0=没配/未启动 1=正在连 2=已连上（有 IP） 3=连失败 */
enum { STA_IDLE = 0, STA_CONNECTING = 1, STA_CONNECTED = 2, STA_FAILED = 3 };

static httpd_handle_t s_srv;
static bool           s_running;
static bool           s_dirty;
static char           s_ssid[33];
static char           s_url[24] = "http://192.168.4.1/";
static esp_netif_t   *s_ap_netif;      /* AP netif 只建一次，重复 create 会泄漏 */
static bool           s_evt_hooked;
static bool           s_radio_up;      /* 射频是否已经 start（APSTA 下不要反复 stop/start） */
static bool           s_ap_on;         /* 设备热点（AP 接口）是否开着；httpd 可以脱离它继续在 STA 上服务 */
static volatile int   s_sta_state = STA_IDLE;

static esp_err_t ap_radio_up(void);   /* 定义在「启动 / 停止」段，前面切模式要用 */
static void ensure_evt_hook(void);    /* Wi-Fi 事件订阅（拿 IP / 断开都要靠它） */
static char           s_sta_ssid[33];
static char           s_sta_pass[65];
static char           s_sta_ip[16];
static int64_t        s_last_sync_us;   /* 上次从 netif 兜底抄状态的时刻（1 秒一次） */

static const char k_html[] =
    "<!DOCTYPE html>"
    "<html lang=\"zh-CN\"><head>"
    "<meta charset=\"utf-8\">"
    "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1,maximum-scale=1\">"
    "<title>SDGOODS 吧唧</title>"
    "<style>"
    "*{box-sizing:border-box;-webkit-tap-highlight-color:transparent}"
    "body{margin:0;padding:18px;font-family:-apple-system,BlinkMacSystemFont,\"PingFang SC\",\"Microsoft YaHei\",sans-serif;background:#0d0d0f;color:#f2f2f2}"
    "h1{font-size:19px;margin:0 0 4px;font-weight:600}"
    ".sub{color:#8a8a92;font-size:12px;margin-bottom:18px}"
    ".card{background:#17171b;border-radius:14px;padding:14px;margin-bottom:14px}"
    ".drop{border:1.5px dashed #3a3a42;border-radius:12px;padding:26px 12px;text-align:center;color:#9a9aa4;font-size:14px}"
    ".drop.on{border-color:#e0b64a;color:#e0b64a}"
    "input[type=file]{display:none}"
    "button{border:0;border-radius:10px;padding:11px 16px;font-size:14px;background:#e0b64a;color:#1a1a1a;font-weight:600}"
    "button.ghost{background:#2a2a31;color:#d0d0d8;font-weight:400}"
    "button:disabled{opacity:.45}"
    ".row{display:flex;gap:10px;align-items:center;flex-wrap:wrap}"
    ".bar{height:6px;background:#26262d;border-radius:3px;overflow:hidden;margin-top:12px;display:none}"
    ".bar i{display:block;height:100%;width:0;background:#e0b64a;transition:width .15s}"
    ".grid{display:grid;grid-template-columns:repeat(3,1fr);gap:8px}"
    ".item{position:relative;aspect-ratio:1;border-radius:10px;overflow:hidden;background:#000}"
    ".item img{width:100%;height:100%;object-fit:cover;display:block}"
    ".item .gif{position:absolute;left:5px;top:5px;background:#000a;color:#e0b64a;font-size:10px;padding:1px 5px;border-radius:4px}"
    ".item .del{position:absolute;right:4px;top:4px;width:22px;height:22px;line-height:22px;text-align:center;border-radius:11px;background:#000b;color:#fff;font-size:14px}"
    ".item.bad{outline:2px solid #d0453f;outline-offset:-2px}"
    ".item .warn{position:absolute;left:0;right:0;bottom:0;background:#d0453fcc;color:#fff;font-size:10px;line-height:1.3;padding:3px 4px;text-align:center}"
    ".empty{color:#6a6a72;font-size:13px;padding:8px 0}"
    "select{background:#26262d;color:#f2f2f2;border:0;border-radius:8px;padding:9px 10px;font-size:14px}"
    ".hint{color:#7a7a82;font-size:12px;margin-top:8px;line-height:1.5}"
    "</style></head><body>"
    "<h1>电子吧唧</h1>"
    "<div class=\"sub\">连到这台徽章的热点后，在此上传图片或 GIF</div>"
    "<div class=\"card\">"
    "  <div class=\"drop\" id=\"drop\">"
    "    <div>点此选择图片</div>"
    "    <div style=\"font-size:12px;margin-top:6px;color:#6a6a72\">JPG / PNG / GIF，单张 ≤ 4MB（自动缩放）</div>"
    "  </div>"
    "  <div class=\"bar\" id=\"bar\"><i id=\"barf\"></i></div>"
    "  <div class=\"hint\" id=\"stat\"></div>"
    "  <input type=\"file\" id=\"file\" accept=\"image/*\" multiple>"
    "</div>"
    "<div class=\"card\">"
    "  <div style=\"font-size:14px;margin-bottom:10px\">传图方式</div>"
    "  <div class=\"hint\" id=\"wst\" style=\"margin:0 0 10px\"></div>"
    "  <div class=\"row\">"
    "    <input id=\"wssid\" placeholder=\"Wi-Fi 名称\" style=\"flex:1;min-width:120px;background:#26262d;color:#f2f2f2;border:0;border-radius:8px;padding:9px 10px;font-size:14px\">"
    "    <input id=\"wpass\" type=\"password\" placeholder=\"密码\" style=\"flex:1;min-width:100px;background:#26262d;color:#f2f2f2;border:0;border-radius:8px;padding:9px 10px;font-size:14px\">"
    "  </div>"
    "  <div class=\"row\" style=\"margin-top:10px\">"
    "    <button id=\"wjoin\">连同一个 Wi-Fi</button>"
    "    <button class=\"ghost\" id=\"wap\">切回设备热点</button>"
    "  </div>"
    "  <div class=\"hint\">连上同一台路由器后，手机不用切 Wi-Fi 也能传图；地址会变成这台徽章在路由器上的 IP。首次配置请先用设备热点打开本页。</div>"
    "</div>"
    "<div class=\"card\">"
    "  <div class=\"row\" style=\"justify-content:space-between;margin-bottom:10px\">"
    "    <div style=\"font-size:14px\">已在徽章里</div>"
    "    <div class=\"row\">"
    "      <select id=\"iv\">"
    "        <option value=\"0\">不自动切</option>"
    "        <option value=\"3\">3 秒</option>"
    "        <option value=\"5\">5 秒</option>"
    "        <option value=\"10\">10 秒</option>"
    "        <option value=\"30\">30 秒</option>"
    "        <option value=\"60\">60 秒</option>"
    "      </select>"
    "      <button class=\"ghost\" onclick=\"reload()\">刷新</button>"
    "    </div>"
    "  </div>"
    "  <div class=\"grid\" id=\"grid\"></div>"
    "  <div class=\"empty\" id=\"empty\">还没有图片</div>"
    "</div>"
    "<script>"
    "var $=function(i){return document.getElementById(i)};"
    "function fmt(b){return b>1048576?(b/1048576).toFixed(1)+\" MB\":Math.round(b/1024)+\" KB\"}"
    "/* 缩略图由**设备**出图：/thumb 直接回一张 132x132 的 JPEG（约 4 KB）。"
    "   以前是前端 fetch /img 拿整份文件（.bin 259 KB、动图 2.5 MB）再逐像素还原，"
    "   而设备 httpd 是单线程的，一张张排队下必然拖死 —— 网页上就永远看不到图。"
    "   仍然排队：一张加载完再取下一张，别给单线程的 httpd 加并发。 */"
    "var thumbQueue=[],thumbBusy=false;"
    "function pumpThumbs(){"
    "  if(thumbBusy||!thumbQueue.length)return;"
    "  var it=thumbQueue.shift();thumbBusy=true;"
    "  it.im.onload=function(){thumbBusy=false;pumpThumbs()};"
    "  it.im.onerror=function(){thumbBusy=false;pumpThumbs()};"
    "  it.im.src=\"/thumb?name=\"+encodeURIComponent(it.name);"
    "}"
    "function reload(){"
    "  fetch(\"/list\",{cache:\"no-store\"}).then(function(r){return r.json()}).then(function(j){"
    "    $(\"iv\").value=String(j.interval);"
    "    var g=$(\"grid\");g.innerHTML=\"\";thumbQueue.length=0;thumbBusy=false;"
    "    $(\"empty\").style.display=j.files.length?\"none\":\"block\";"
    "    j.files.forEach(function(f){"
    "      var d=document.createElement(\"div\");d.className=\"item\"+(f.bad?\" bad\":\"\");"
    "      if(f.bad){"
    "        /* 过不了自校验的 .bin（历史截断文件）：设备不会显示它，这里也不要去取"
    "           （取回来也是半张图），直接画一个红色坏块，让用户点 × 删掉。 */"
    "        var bad=document.createElement(\"div\");"
    "        bad.style.cssText=\"width:100%;height:100%;background:#1a1010\";"
    "        d.appendChild(bad);"
    "      } else if(f.raw){"
    "        /* .bin 是设备原生位图（4 字节头 + RGB565），浏览器不能直接当图片显示。"
    "           但格式极简单，这里直接取字节在 canvas 上还原 —— 不占设备 CPU，"
    "           也不用在固件里塞 PNG 编码器。 */"
    "        /* 设备端已编成 JPEG，这里就是一张普通图片 */"
    "        var im=document.createElement(\"img\");"
    "        im.style.cssText=\"width:100%;height:100%;object-fit:contain;background:#000\";"
    "        d.appendChild(im);"
    "        thumbQueue.push({im:im,name:f.name});"
    "      } else {"
    "        var im=document.createElement(\"img\");im.src=\"/img?name=\"+encodeURIComponent(f.name);"
    "        d.appendChild(im);"
    "      }"
    "      if(f.bad){var t=document.createElement(\"div\");t.className=\"warn\";t.textContent=\"文件损坏 请删除\";d.appendChild(t)}"
    "      else if(f.anim){var t=document.createElement(\"div\");t.className=\"gif\";t.textContent=\"ANIM\";d.appendChild(t)}"
    "      var x=document.createElement(\"div\");x.className=\"del\";x.textContent=\"×\";"
    "      x.onclick=function(){if(confirm(\"删除 \"+f.name+\" ?\")){"
    "        fetch(\"/delete?name=\"+encodeURIComponent(f.name),{method:\"POST\",cache:\"no-store\"})"
    "          .then(function(r){if(!r.ok)return r.text().then(function(t){alert(\"删除失败：\"+t)});reload()})"
    "          .catch(function(e){alert(\"删除失败：\"+e)})}};"
    "      d.appendChild(x);g.appendChild(d);"
    "    });"
    "    pumpThumbs();"
    "  }).catch(function(){})"
    "}"
    "function wifistat(){"
    "  fetch(\"/wifi\").then(function(r){return r.json()}).then(function(j){"
    "    var m={0:\"当前：设备热点\",1:\"正在连 \"+j.ssid+\" ...\",2:\"已连上 \"+j.ssid+\" · \"+j.url,3:\"连不上 \"+j.ssid+\"，检查密码或改用热点\"};"
    "    var s=m[j.state]||\"\";"
    "    if(j.state===2&&!j.ap)s+=\"（热点已关，走局域网就行）\";"
    "    $(\"wst\").textContent=s;"
    "    $(\"wap\").textContent=j.ap?\"关掉设备热点\":\"打开设备热点\";"
    "    $(\"wap\").onclick=function(){"
    "      fetch(\"/wifi?ap=\"+(j.ap?\"0\":\"1\"),{method:\"POST\"})"
    "        .then(function(r){if(!r.ok)return r.text().then(function(t){throw t});return r.text()})"
    "        .then(function(){setTimeout(wifistat,800)})"
    "        .catch(function(e){$(\"wst\").textContent=\"切换失败: \"+e})"
    "    };"
    "    if(j.saved)$(\"wssid\").value=j.saved;"
    "  }).catch(function(){})"
    "}"
    "$(\"wjoin\").onclick=function(){"
    "  var s=$(\"wssid\").value.trim();if(!s){alert(\"先填 Wi-Fi 名称\");return}"
    "  this.disabled=true;var self=this;"
    "  fetch(\"/wifi?ssid=\"+encodeURIComponent(s)+\"&pass=\"+encodeURIComponent($(\"wpass\").value),{method:\"POST\"})"
    "    .then(function(r){if(!r.ok)return r.text().then(function(t){throw t});return r.json()})"
    "    .then(function(j){$(\"wst\").textContent=\"已提交，设备正在连 \"+j.ssid+\"\"})"
    "    .catch(function(e){$(\"wst\").textContent=\"设置失败: \"+e})"
    "    .then(function(){self.disabled=false;setTimeout(wifistat,1500)})"
    "};"
    "wifistat();setInterval(wifistat,3000);"
    "$(\"iv\").onchange=function(){fetch(\"/interval?sec=\"+this.value,{method:\"POST\"})};"
    "$(\"drop\").onclick=function(){$(\"file\").click()};"
    "[\"dragenter\",\"dragover\"].forEach(function(e){$(\"drop\").addEventListener(e,function(v){v.preventDefault();$(\"drop\").classList.add(\"on\")})});"
    "[\"dragleave\",\"drop\"].forEach(function(e){$(\"drop\").addEventListener(e,function(v){v.preventDefault();$(\"drop\").classList.remove(\"on\")})});"
    "$(\"drop\").addEventListener(\"drop\",function(v){upload(v.dataTransfer.files)});"
    "$(\"file\").onchange=function(){upload(this.files);this.value=\"\"};"
    "/* 非 GIF：在手机上就转成 LVGL 原生 .bin（4 字节头 + RGB565 大端像素）。"
    "   为什么不在设备上转：设备解码 360x360 PNG 实测要 1~2 秒（日志 gap=1210ms），"
    "   每次翻页都卡这么久，用户会以为滑动没生效。.bin 是 LVGL 自带的原始格式，"
    "   显示时零解码、直接按行读文件，翻页立刻跟手。手机侧只是多 20ms 的 canvas 活。 */"
    "function toBin(file,cb){"
    "  var url=URL.createObjectURL(file);"
    "  var im=new Image();"
    "  im.onload=function(){"
    "    var w=im.naturalWidth,h=im.naturalHeight;"
    "    /* 一律输出 360x360 画布：设备侧 LVGL 8 的 lv_img_set_zoom 走 transform 分支，"
    "       真机对 .bin 直接画不出（全黑）。所以缩放必须在这里做完。"
    "       [!] 这块屏是**直径 360 的圆屏**，四角会被圆边切掉（见 sdgoods_ui.h）。"
    "       按方形铺满画布，图的四个角就在圆外 —— 真机上就是「图被切得很厉害」。"
    "       所以按「四角正好落在圆上」贴合：sh=360/sqrt(a^2+1)，sw=a*sh，"
    "       方形图最大 254x254；其余填黑。 */"
    "    var cw=360,ch=360;"
    "    var k=360/Math.sqrt(w*w+h*h);"
    "    /* k 已保证对角线=直径、四角落在圆上；再夹一下防取整越界 */"
    "    var dw=Math.max(1,Math.min(cw,Math.round(w*k))),dh=Math.max(1,Math.min(ch,Math.round(h*k)));"
    "    var c=document.createElement(\"canvas\");c.width=cw;c.height=ch;"
    "    var g=c.getContext(\"2d\");g.fillStyle=\"#000\";g.fillRect(0,0,cw,ch);"
    "    g.drawImage(im,Math.round((cw-dw)/2),Math.round((ch-dh)/2),dw,dh);"
    "    var d=g.getImageData(0,0,cw,ch).data;"
    "    var buf=new ArrayBuffer(4+cw*ch*2);"
    "    var u=new Uint8Array(buf);var dv=new DataView(buf);"
    "    /* 头（小端 32 位，位域：cf 5 | always_zero 3 | reserved 2 | w 11 | h 11）："
    "       cf=4 即 LV_IMG_CF_TRUE_COLOR（3 是 RAW_CHROMA_KEYED，内置解码器不认，会显示 No data） */"
    "    dv.setUint32(0,(4|(cw<<10)|(ch<<21))>>>0,true);"
    "    /* 4x4 Bayer 抖动表：RGB565 每通道只有 5/6 位，直接截断会让渐变出现明显色带，"
    "       加一点有序抖动能把色带打散（代价是极细的纹理，肉眼看不出）。 */"
    "    var bay=[0,8,2,10,12,4,14,6,3,11,1,9,15,7,13,5];"
    "    for(var i=0;i<cw*ch;i++){"
    "      var r=d[i*4],gg=d[i*4+1],b=d[i*4+2];"
    "      var x=i%cw,y=(i/cw)|0;"
    "      var dv4=(bay[(y&3)*4+(x&3)]/16-0.5);"
    "      /* 抖动幅度约 1 个量化步长：5 位步长 8、6 位步长 4 */"
    "      r=Math.max(0,Math.min(255,r+dv4*8));"
    "      gg=Math.max(0,Math.min(255,gg+dv4*4));"
    "      b=Math.max(0,Math.min(255,b+dv4*8));"
    "      /* 必须按 lv_color_t 的**内存布局**写，不是按 RGB565 数值写："
    "         本工程 CONFIG_LV_COLOR_16_SWAP=y，lv_color16_t 是"
    "         {green_h:3, red:5, blue:5, green_l:3}，小端序即"
    "         字节0 = green_h | (red<<3)，字节1 = blue | (green_l<<5)。"
    "         ⚠️ 绿色是 **6 位**：green_h = g>>5，green_l = (g>>2)&7（6 位值的低 3 位），"
    "         写成 (g&7) 会把 8 位值的低 3 位当低位用 ⇒ 绿色整体偏移（真机踩过：颜色发闷/偏黄绿）。"
    "         按 (r<<11)|(g<<5)|b 写则会红蓝错位。 */"
    "      u[4+i*2]=((gg>>5)&7)|(((r>>3)&31)<<3);"
    "      u[5+i*2]=((b>>3)&31)|(((gg>>2)&7)<<5);"
    "    }"
    "    URL.revokeObjectURL(url);"
    "    cb(new Blob([buf],{type:\"application/octet-stream\"}),cw,ch)"
    "  };"
    "  im.onerror=function(){URL.revokeObjectURL(url);cb(null,0,0)};"
    "  im.src=url"
    "}"
    "function upload(list){"
    "  if(!list||!list.length)return;"
    "  var i=0;"
    "  function next(){"
    "    if(i>=list.length){$(\"bar\").style.display=\"none\";$(\"stat\").textContent=\"完成\";reload();return}"
    "    var f=list[i++];"
    "    $(\"bar\").style.display=\"block\";$(\"barf\").style.width=\"0\";"
    "    $(\"stat\").textContent=\"上传 \"+f.name+\" (\"+i+\"/\"+list.length+\")\";"
    "    var isGif=/(\\.gif)$/i.test(f.name)||f.type===\"image/gif\";"
    "    if(isGif){send(f,f.name,f.size,0,0);return}"
    "    toBin(f,function(b,w,h){"
    "      if(!b){$(\"stat\").textContent=f.name+\" 读不出这张图\";setTimeout(next,400);return}"
    "      send(b,f.name.replace(/\\.[^.]*$/,\"\")+\".bin\",b.size,w,h)"
    "    })"
    "  }"
    "  function send(blob,name,size,w,h){"
    "    var x=new XMLHttpRequest();"
    "    x.open(\"POST\",\"/upload?name=\"+encodeURIComponent(name));"
    "    x.upload.onprogress=function(e){if(e.lengthComputable)$(\"barf\").style.width=(e.loaded/e.total*100)+\"%\"};"
    "    x.onload=function(){"
    "      if(x.status===200){$(\"stat\").textContent=name+\" 已上传 (\"+fmt(size)+(w?\" \"+w+\"x\"+h:\"\")+\")\"}"
    "      else{$(\"stat\").textContent=name+\" 失败: \"+x.responseText}"
    "      setTimeout(next,150)"
    "    };"
    "    x.onerror=function(){$(\"stat\").textContent=\"网络错误\";setTimeout(next,300)};"
    "    x.send(blob);"
    "  }"
    "  next();"
    "}"
    "reload();"
    "</script></body></html>"
    ;

/* ===========================================================================
 * 小工具
 * ========================================================================= */

/* 从查询串里取 name= 的值（URL 解码 %XX 与 +）。返回 false 表示没这个参数。 */
static bool query_get(const char *query, const char *key, char *out, size_t out_len)
{
    if (!query || !key || !out || out_len < 2) {
        return false;
    }
    const size_t klen = strlen(key);
    const char *p = query;
    while (p && *p) {
        if (strncmp(p, key, klen) == 0 && p[klen] == (char)0x3D) {
            p += klen + 1;
            size_t o = 0;
            while (*p && *p != (char)0x26 && o + 1 < out_len) {
                if (*p == (char)0x25 && p[1] && p[2]) {
                    int hi = 0, lo = 0;
                    const char a = p[1], b = p[2];
                    hi = (a >= 0x30 && a <= 0x39) ? (a - 0x30)
                       : (a >= 0x41 && a <= 0x46) ? (a - 0x41 + 10)
                       : (a >= 0x61 && a <= 0x66) ? (a - 0x61 + 10) : -1;
                    lo = (b >= 0x30 && b <= 0x39) ? (b - 0x30)
                       : (b >= 0x41 && b <= 0x46) ? (b - 0x41 + 10)
                       : (b >= 0x61 && b <= 0x66) ? (b - 0x61 + 10) : -1;
                    if (hi >= 0 && lo >= 0) {
                        out[o++] = (char)((hi << 4) | lo);
                        p += 3;
                        continue;
                    }
                }
                out[o++] = (*p == (char)0x2B) ? (char)0x20 : *p;
                p++;
            }
            out[o] = 0;
            return o > 0;
        }
        const char *amp = strchr(p, (char)0x26);
        if (!amp) {
            break;
        }
        p = amp + 1;
    }
    return false;
}

/* 取 URL 里的查询串部分（不含 ?） */
static const char *uri_query(const char *uri)
{
    const char *q = strchr(uri, (char)0x3F);
    return q ? q + 1 : "";
}

static const char *ext_of(const char *name)
{
    const char *dot = strrchr(name, (char)0x2E);
    return dot ? dot + 1 : "";
}

static bool ext_is(const char *name, const char *want)
{
    const char *e = ext_of(name);
    const size_t n = strlen(e);
    const size_t w = strlen(want);
    if (n != w) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = e[i];
        if (c >= 0x41 && c <= 0x5A) {
            c = (char)(c - 0x41 + 0x61);
        }
        if (c != want[i]) {
            return false;
        }
    }
    return true;
}

/* ===========================================================================
 * 处理函数
 * ========================================================================= */

/* ---- Wi-Fi 模式（AP / STA）配置接口，供网页切换 ---- */

static void nvs_save_str(const char *key, const char *val)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    (void)nvs_set_str(h, key, val ? val : "");
    (void)nvs_commit(h);
    nvs_close(h);
}

static bool nvs_load_str(const char *key, char *out, size_t out_len)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = out_len;
    const esp_err_t err = nvs_get_str(h, key, out, &len);
    nvs_close(h);
    if (err != ESP_OK) {
        out[0] = 0;
        return false;
    }
    return out[0] != 0;
}

/* ---------------------------------------------------------------------------
 * 凭据来源：**信驱动，不信本应用自己的 NVS**
 *
 * ESP-IDF 的 Wi-Fi 驱动自己会把 sta.ssid / sta.pswd 存进 NVS 的 "nvs.net80211"
 * 命名空间（CONFIG_ESP_WIFI_NVS_ENABLED=y），设备在启动器 / 出厂固件里配过的网
 * 就存在那儿。本应用另有一套 "badge" 命名空间（老版本留下的），两套会打架：
 * 用户在启动器里连好了路由器，进来却因为本应用自己那份是空/过期，屏幕还写着
 * 192.168.4.1（真机反馈）。
 *
 * 所以规则改成：驱动里有凭据 ⇒ 直接沿用（不许再 set_config 覆盖，也不需要重配）；
 * 驱动里没有 ⇒ 才退回本应用保存过的那份。
 * ------------------------------------------------------------------------- */
static bool sta_cfg_from_driver(char *ssid, size_t ssid_sz, char *pass, size_t pass_sz)
{
    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    if (esp_wifi_get_config(WIFI_IF_STA, &wc) != ESP_OK) {
        return false;
    }
    /* ssid 是 uint8_t[32]，满 32 字节时没有结尾 0，必须自己截断 */
    const size_t sl = strnlen((const char *)wc.sta.ssid, sizeof(wc.sta.ssid));
    if (sl == 0) {
        return false;
    }
    const size_t n = (sl < ssid_sz - 1) ? sl : ssid_sz - 1;
    memcpy(ssid, wc.sta.ssid, n);
    ssid[n] = 0;
    strlcpy(pass, (const char *)wc.sta.password, pass_sz);
    return true;
}

/* 解析出「要用哪个路由器」并填好 s_sta_ssid / s_sta_pass。
 * 返回 true = 有可用凭据（来源可能是驱动 NVS，也可能是本应用保存的那份）。
 * 是否需要 set_config 由 wifi_use_sta() 自己比对驱动里的当前配置决定。 */
static bool sta_resolve_cred(void)
{
    char ssid[33] = {0};
    char pass[65] = {0};
    if (sta_cfg_from_driver(ssid, sizeof(ssid), pass, sizeof(pass))) {
        strlcpy(s_sta_ssid, ssid, sizeof(s_sta_ssid));
        strlcpy(s_sta_pass, pass, sizeof(s_sta_pass));
        ESP_LOGI(TAG, "STA creds from system (nvs net80211): '%s'", s_sta_ssid);
        return true;
    }
    if (nvs_load_str(NVS_KEY_SSID, ssid, sizeof(ssid))) {
        (void)nvs_load_str(NVS_KEY_PASS, pass, sizeof(pass));
        strlcpy(s_sta_ssid, ssid, sizeof(s_sta_ssid));
        strlcpy(s_sta_pass, pass, sizeof(s_sta_pass));
        ESP_LOGI(TAG, "STA creds from app (badge ns): '%s'", s_sta_ssid);
        return true;
    }
    ESP_LOGI(TAG, "no wifi creds anywhere: hotspot only");
    return false;
}

/* 从 netif 抄一遍 STA 的真实状态。
 *
 * 为什么不能只靠 Wi-Fi 事件：驱动在 esp_wifi_start() 时就会用 NVS 里的凭据自动连上，
 * 那条 IP_EVENT 可能在我们订阅事件之前就发完了 ⇒ 永久错过，屏幕上于是停在
 * 192.168.4.1，而手机其实应该打开 http://<设备IP>/（真机反馈的正是这个）。
 * 每秒最多抄一次，成本只是读一次 netif 的 IP。 */
static void sta_sync_from_netif(void)
{
    const int64_t now = esp_timer_get_time();
    if (s_last_sync_us != 0 && now - s_last_sync_us < 500000) {
        return;
    }
    s_last_sync_us = now;

    esp_netif_t *nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (!nif) {
        return;
    }
    esp_netif_ip_info_t ip;
    if (esp_netif_get_ip_info(nif, &ip) == ESP_OK && ip.ip.addr != 0) {
        char buf[16];
        snprintf(buf, sizeof(buf), IPSTR, IP2STR(&ip.ip));
        if (strcmp(buf, s_sta_ip) != 0) {
            snprintf(s_sta_ip, sizeof(s_sta_ip), "%s", buf);
            snprintf(s_url, sizeof(s_url), "http://%s/", s_sta_ip);
            ESP_LOGI(TAG, "STA ip from netif: %s", s_sta_ip);
        }
        s_sta_state = STA_CONNECTED;
    } else if (s_sta_state == STA_CONNECTED) {
        /* 连上过又掉了：交给驱动重连，屏幕先回到「正在连」 */
        s_sta_state = STA_CONNECTING;
        s_sta_ip[0] = 0;
    }
}

/* 从 AP 切到 STA（连路由器）。成功返回 ESP_OK 且 s_url 变成局域网地址。 */
static esp_err_t wifi_use_sta(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    strlcpy(s_sta_ssid, ssid, sizeof(s_sta_ssid));
    strlcpy(s_sta_pass, pass ? pass : "", sizeof(s_sta_pass));

    esp_err_t err = sdgoods_wifi_init();
    if (err != ESP_OK) {
        return err;
    }
    ensure_evt_hook();   /* 必须先挂事件：否则拿不到 IP、也看不到断开原因 */

    /* APSTA：热点**不关**，去连路由器。为什么不做成纯 STA：
     * 用户在「设备热点」页面里填路由器密码，一切到纯 STA 手机立刻就掉线了，
     * 网页拿不到成功/失败的回执，只能猜。APSTA 下 192.168.4.1 一直在，
     * 手机可以停在页面上看进度；连上之后同一个页面又多一个局域网地址可用。 */
    err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) {
        return err;
    }

    /* 驱动里已经是同一个 SSID 就别再 set_config：重复写会把驱动刚建好的
     * 连接状态冲掉，重连一次要多花 1~2 秒（用户在启动器里已经连好网的情况下尤其明显）。 */
    char cur_ssid[33] = {0};
    char cur_pass[65] = {0};
    const bool same = sta_cfg_from_driver(cur_ssid, sizeof(cur_ssid), cur_pass, sizeof(cur_pass))
                      && strcmp(cur_ssid, s_sta_ssid) == 0
                      && strcmp(cur_pass, s_sta_pass) == 0;

    if (!same) {
        wifi_config_t wc;
        memset(&wc, 0, sizeof(wc));
        strlcpy((char *)wc.sta.ssid, s_sta_ssid, sizeof(wc.sta.ssid));
        strlcpy((char *)wc.sta.password, s_sta_pass, sizeof(wc.sta.password));
        wc.sta.threshold.authmode = (s_sta_pass[0] != 0) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        err = esp_wifi_set_config(WIFI_IF_STA, &wc);
        if (err != ESP_OK) {
            return err;
        }
    }
    if (!s_radio_up) {
        s_sta_state = STA_CONNECTING;
        err = esp_wifi_start();
        if (err != ESP_OK) {
            s_sta_state = STA_FAILED;
            return err;
        }
        s_radio_up = true;
        (void)sdgoods_wifi_apply_tx_power();   /* stop/start 之后补一次（见 sdgoods_wifi.h） */
    }
    /* 已经连上（IP 也在）就别断开重连 —— 那会把正在传图的手机踢掉 */
    s_last_sync_us = 0;
    sta_sync_from_netif();
    if (s_sta_state == STA_CONNECTED && s_sta_ip[0] != 0) {
        ESP_LOGI(TAG, "STA already online: '%s' %s", s_sta_ssid, s_sta_ip);
        return ESP_OK;
    }
    s_sta_state = STA_CONNECTING;
    (void)esp_wifi_connect();
    ESP_LOGI(TAG, "STA connecting to '%s' (APSTA, AP still up)", s_sta_ssid);
    return ESP_OK;
}

/* 从 STA 切回 AP（手机直连设备热点）。 */
static esp_err_t wifi_use_ap(void)
{
    (void)esp_wifi_disconnect();
    esp_err_t err = ap_radio_up();         /* 只切射频，httpd 与文件服务保持不动 */
    if (err == ESP_OK) {
        s_sta_state = STA_IDLE;
        s_sta_ip[0] = 0;
    }
    return err;
}

/* Wi-Fi 事件：STA 连上/断开/拿到 IP 都在这里更新状态与访问地址，
 * 网页轮询 /wifi 就能看到进度。AP 模式下这些事件不会来。 */
static void wifi_evt(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_CONNECTED) {
            ESP_LOGI(TAG, "STA connected to '%s'", s_sta_ssid);
        } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *d = (const wifi_event_sta_disconnected_t *)data;
            ESP_LOGW(TAG, "STA disconnected (reason=%d)", d ? d->reason : -1);
            if (s_sta_state == STA_CONNECTED || s_sta_state == STA_CONNECTING) {
                s_sta_state = STA_FAILED;
                s_sta_ip[0] = 0;
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = (const ip_event_got_ip_t *)data;
        if (e) {
            snprintf(s_sta_ip, sizeof(s_sta_ip), IPSTR, IP2STR(&e->ip_info.ip));
            snprintf(s_url, sizeof(s_url), "http://%s/", s_sta_ip);
            s_sta_state = STA_CONNECTED;
            ESP_LOGI(TAG, "STA got IP %s -> %s", s_sta_ip, s_url);
        }
    }
}

static void ensure_evt_hook(void)
{
    if (s_evt_hooked) {
        return;
    }
    (void)esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_evt, NULL, NULL);
    (void)esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_evt, NULL, NULL);
    s_evt_hooked = true;
}

/* GET  /wifi                  → {"mode":"ap"|"sta","state":0..3,"ssid":"..","url":"..","saved":".."}
 * POST /wifi?ssid=&pass=      → 切到 STA 并保存凭据
 * POST /wifi?ap=1             → 切回 AP 热点 */
static esp_err_t h_wifi(httpd_req_t *req)
{
    const char *q = uri_query(req->uri);
    char ssid[64] = {0};
    char pass[96] = {0};
    char ap[8] = {0};

    if (req->method == HTTP_POST) {
        const bool has_ssid = query_get(q, "ssid", ssid, sizeof(ssid));
        if (has_ssid) {
            (void)query_get(q, "pass", pass, sizeof(pass));
            nvs_save_str(NVS_KEY_SSID, ssid);
            nvs_save_str(NVS_KEY_PASS, pass);
            const esp_err_t err = wifi_use_sta(ssid, pass);
            if (err != ESP_OK) {
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
                return ESP_FAIL;
            }
        } else if (query_get(q, "ap", ap, sizeof(ap))) {
            /* ap=1 开热点（回到 APSTA），ap=0 只关热点（网页留在局域网上）。
             * 注意 ap=0 在没连路由器时会被拒绝 —— 那样谁都连不上了。 */
            const esp_err_t err = badge_httpd_set_ap(ap[0] == '1');
            if (err != ESP_OK) {
                httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, esp_err_to_name(err));
                return ESP_FAIL;
            }
        }
    }

    char saved[64] = {0};
    (void)nvs_load_str(NVS_KEY_SSID, saved, sizeof(saved));
    char buf[220];
    snprintf(buf, sizeof(buf),
             "{\"mode\":\"%s\",\"state\":%d,\"ssid\":\"%s\",\"url\":\"%s\",\"saved\":\"%s\",\"ap\":%s}",
             s_ap_on ? "ap" : "sta", s_sta_state, s_sta_ssid, s_url, saved,
             s_ap_on ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_send(req, k_html, (ssize_t)(sizeof(k_html) - 1));
}

static esp_err_t h_list(httpd_req_t *req)
{
    /* 必须显式禁用缓存：真机问题是删除成功后网页仍显示那张图（删第二次才提示 not found）——
     * 浏览器把 /list 的响应缓存了。
     * 另外原来还写成 text/html，部分浏览器会因此把 fetch().json() 当纯文本处理。 */
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    httpd_resp_set_hdr(req, "Pragma", "no-cache");
    const int n = badge_store_rescan();
    /* This buffer must hold ONE complete file record. A name can be 39 bytes
     * (sequence prefix + original name), and a record looks like
     *   ,{"name":"...","gif":false,"raw":true,"anim":true,"bad":false}
     * which is 98 characters. It used to be char[96] -- once the "anim" field
     * was added it no longer fit, snprintf silently truncated, and the output
     * became illegal JSON like {"files":[,{"name":"...","bad":fal]}.
     * The browser r.json() threw, .catch swallowed it => the list was always
     * empty. That is exactly the "web page shows no images" symptom. */
    char buf[192];
    snprintf(buf, sizeof(buf), "{\"interval\":%d,\"files\":[", badge_store_interval());
    esp_err_t err = httpd_resp_sendstr_chunk(req, buf);
    for (int i = 0; err == ESP_OK && i < n; i++) {
        /* "bad":true 表示这个文件过不了 .bin 自校验（历史截断文件），
         * 设备会跳过不显示；网页上要标出来，让用户点 × 删掉。 */
        /* "anim":true = .banim（预渲染动图）。它和 .bin 一样是原始 RGB565，
         * 网页用 canvas 还原首帧当缩略图，所以也标 raw。 */
        const int len = snprintf(buf, sizeof(buf), "%s{\"name\":\"%s\",\"gif\":%s,\"raw\":%s,\"anim\":%s,\"bad\":%s}",
                                 (i == 0) ? "" : ",", badge_store_name(i),
                                 badge_store_is_gif(i) ? "true" : "false",
                                 (ext_is(badge_store_name(i), "bin") || badge_store_is_anim(i)) ? "true" : "false",
                                 badge_store_is_anim(i) ? "true" : "false",
                                 badge_store_is_bad(i) ? "true" : "false");
        if (len < 0 || (size_t)len >= sizeof(buf)) {
            /* Fail loudly instead of emitting half a record that breaks JSON.parse. */
            ESP_LOGE(TAG, "list record truncated (need %d, have %u)", len, (unsigned)sizeof(buf));
            err = ESP_FAIL;
            break;
        }
        err = httpd_resp_sendstr_chunk(req, buf);
    }
    if (err == ESP_OK) {
        err = httpd_resp_sendstr_chunk(req, "]}");
    }
    if (err == ESP_OK) {
        err = httpd_resp_sendstr_chunk(req, NULL);
    }
    return err;
}

static esp_err_t h_upload(httpd_req_t *req)
{
    char name[64];
    if (!query_get(uri_query(req->uri), "name", name, sizeof(name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing name");
        return ESP_FAIL;
    }
    /* 只收 PNG / GIF：LVGL 8.3 在本工程只编了这两个解码器（CONFIG_LV_USE_PNG / GIF），
     * CONFIG_LV_USE_SJPG 未开且 lv_sjpg 只认 .sjpg 分片格式，裸 .jpg 会静默显示黑屏。
     * 网页端已把 JPG 用 canvas 转成 PNG 再上传，这里再兜一层：直接 400 + 明确文案，
     * 免得又变成「传上去了但屏幕全黑」这种猜不出原因的现场。 */
    /* .bin = LVGL 原生位图（4 字节头 + RGB565 像素），显示时零解码；
     * 网页把所有非 GIF 图片都在手机上转成它，所以正常上传只会见到 .bin / .gif。
     * PNG 仍保留 —— 老的固件/第三方脚本可能还按 PNG 传。 */
    if (!(ext_is(name, "bin") || ext_is(name, "png") || ext_is(name, "gif"))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "only bin/gif/png");
        return ESP_FAIL;
    }
    const size_t want = req->content_len;
    if (want == 0) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "empty body");
        return ESP_FAIL;
    }
    if (want > BADGE_MAX_BYTES) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "file too large");
        return ESP_FAIL;
    }

    badge_writer_t *w = badge_store_writer_open(name);
    if (!w) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "cannot create file");
        return ESP_FAIL;
    }

    char *buf = malloc(UPLOAD_CHUNK);
    if (!buf) {
        badge_store_writer_close(w, false);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no mem");
        return ESP_FAIL;
    }

    size_t got = 0;
    esp_err_t err = ESP_OK;
    while (got < want) {
        const int r = httpd_req_recv(req, buf, UPLOAD_CHUNK);
        if (r <= 0) {
            ESP_LOGW(TAG, "recv broke at %u/%u (%d)", (unsigned)got, (unsigned)want, r);
            err = ESP_FAIL;
            break;
        }
        if (badge_store_writer_write(w, buf, (size_t)r) != ESP_OK) {
            err = ESP_FAIL;
            break;
        }
        got += (size_t)r;
    }
    free(buf);

    /* writer_close 会再校验一遍 .bin（头声明的 w*h*2+4 必须真的落盘），
     * 不合格的文件在那里就被删掉了。这里把两种失败分开报，方便定位：
     * 传一半断掉 vs 内容本身不完整。 */
    const bool ok = (err == ESP_OK && got == want);
    const esp_err_t cerr = badge_store_writer_close(w, ok);
    if (!ok) {
        char msg[64];
        snprintf(msg, sizeof(msg), "write failed (%u/%u bytes)", (unsigned)got, (unsigned)want);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, msg);
        return ESP_FAIL;
    }
    if (cerr != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "incomplete image data");
        return ESP_FAIL;
    }
    s_dirty = true;
    ESP_LOGI(TAG, "upload ok: %s (%u bytes)", name, (unsigned)got);

    /* GIF 不在设备上在线解码 —— 交给后台任务转成 .banim（预渲染好的 360x360 帧）。
     * 真机实测 lv_gif 每帧要 397ms（LVGL 线程被占满 ⇒ 卡、手势失灵、轮播停），
     * 而 .banim 播放每帧只要一次整屏重绘。转换要几秒，所以这里只排队、不等待：
     * HTTP 立刻回 ok，屏幕上那张 GIF 先按老方式显示，转完自动替换。 */
    if (ext_is(name, "gif")) {
        /* 找到刚落盘的实际文件名（存盘时会加 <序号>_ 前缀） */
        char stored[BADGE_NAME_MAX] = {0};
        const size_t want_len = strlen(name);
        for (int i = 0; i < badge_store_count(); i++) {
            const char *fn = badge_store_name(i);
            if (!fn) {
                continue;
            }
            const size_t fl = strlen(fn);
            if (fl >= want_len && strcmp(fn + (fl - want_len), name) == 0) {
                snprintf(stored, sizeof(stored), "%s", fn);
                break;
            }
        }
        if (stored[0]) {
            /* 输出名沿用同一个 <序号> 前缀 + .banim：轮播顺序保持不变 */
            char out_name[BADGE_NAME_MAX];
            snprintf(out_name, sizeof(out_name), "%s", stored);
            char *dot = strrchr(out_name, '.');
            if (dot) {
                *dot = 0;
            }
            strlcat(out_name, BADGE_ANIM_EXT, sizeof(out_name));

            for (int i = 0; i < badge_store_count(); i++) {
                if (badge_store_name(i) && strcmp(badge_store_name(i), stored) == 0) {
                    if (!badge_anim_queue_gif(badge_store_fs_path(i), badge_store_path(i), out_name)) {
                        ESP_LOGW(TAG, "cannot queue anim conversion for %s", stored);
                    }
                    break;
                }
            }
        }
    }

    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t h_delete(httpd_req_t *req)
{
    char name[64];
    if (!query_get(uri_query(req->uri), "name", name, sizeof(name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing name");
        return ESP_FAIL;
    }
    const esp_err_t err = badge_store_delete(name);
    s_dirty = true;
    httpd_resp_set_type(req, "text/plain");
    if (err != ESP_OK) {
        /* 明确告诉网页「这个文件已经不在了」。以前返 200 + "not found"，
         * JS 看不出区别，刷新后图还在就像「删不掉」。 */
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        return ESP_FAIL;
    }
    return httpd_resp_sendstr(req, "ok");
}

static esp_err_t h_interval(httpd_req_t *req)
{
    char v[16];
    int sec = badge_store_interval();
    if (query_get(uri_query(req->uri), "sec", v, sizeof(v))) {
        sec = atoi(v);
        badge_store_set_interval(sec);
        s_dirty = true;
    }
    char out[32];
    snprintf(out, sizeof(out), "%d", sec);
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, out);
}

static esp_err_t h_img(httpd_req_t *req)
{
    char name[64];
    if (!query_get(uri_query(req->uri), "name", name, sizeof(name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing name");
        return ESP_FAIL;
    }
    /* 只允许访问本 app 目录里已登记的文件名，杜绝路径穿越 */
    int idx = -1;
    for (int i = 0; i < badge_store_count(); i++) {
        if (strcmp(badge_store_name(i), name) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        return ESP_FAIL;
    }

    const char *path = badge_store_fs_path(idx);
    if (!path) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        return ESP_FAIL;
    }
    FILE *fp = fopen(path, "rb");
    if (!fp) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "open failed");
        return ESP_FAIL;
    }

    const bool gif = ext_is(name, "gif");
    const bool png = ext_is(name, "png");
    /* .bin 是 LVGL 原生位图，浏览器不认识，给 octet-stream 只会触发下载；
     * 这里没有在线预览的需求（缩略图由网页用占位块代替），随便给个图片 MIME 更安全。 */
    const bool anim = badge_store_is_anim(idx);
    httpd_resp_set_type(req, gif ? "image/gif" : png ? "image/png" :
                             anim ? "application/octet-stream" : "image/bmp");
    /* 同名文件重传后 URL 不变，不禁缓存会让人看到旧图 */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");

    char *buf = malloc(UPLOAD_CHUNK);
    if (!buf) {
        fclose(fp);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no mem");
        return ESP_FAIL;
    }
    esp_err_t err = ESP_OK;
    size_t n;
    while ((n = fread(buf, 1, UPLOAD_CHUNK, fp)) > 0) {
        if (httpd_resp_send_chunk(req, buf, (ssize_t)n) != ESP_OK) {
            err = ESP_FAIL;
            break;
        }
    }
    free(buf);
    fclose(fp);
    if (err == ESP_OK) {
        err = httpd_resp_send_chunk(req, NULL, 0);
    }
    return err;
}

/* GET /thumb?name=... -- thumbnail as JPEG, roughly 4 KB.
 *
 * Why this endpoint exists: the web page used to fetch /img for the WHOLE file
 * and decode it pixel by pixel in JS. A .bin is 259 KB and a .banim is 2.5 MB,
 * while the device httpd is single threaded (measured: /list stopped after 190
 * bytes of headers, /img gave up around 21 KB). Downloading those one after
 * another wedged the server, which is exactly the "uploaded images never show
 * up on the web page" symptom.
 *
 * Now the device renders the thumbnail: read frame 0, downscale to 132x132,
 * encode JPEG. 60x less traffic and the browser gets a real image.
 * Encoder is the platform's sdgoods_jpeg (jpegenc, native RGB565 support).
 */
#define THUMB_SIZE 132

static esp_err_t h_thumb(httpd_req_t *req)
{
    char name[64];
    if (!query_get(uri_query(req->uri), "name", name, sizeof(name))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing name");
        return ESP_FAIL;
    }
    int idx = -1;
    for (int i = 0; i < badge_store_count(); i++) {
        if (strcmp(badge_store_name(i), name) == 0) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "not found");
        return ESP_FAIL;
    }
    const char *fp = badge_store_fs_path(idx);
    FILE *f = fp ? fopen(fp, "rb") : NULL;
    if (!f) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "open failed");
        return ESP_FAIL;
    }

    /* Read the header to locate frame 0 and learn the source size. */
    uint32_t off = 0;
    uint32_t sw = 0;
    uint32_t sh = 0;
    uint8_t hdr[BADGE_ANIM_HDR_SIZE];
    if (fread(hdr, 1, 4, f) != 4) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad header");
        return ESP_FAIL;
    }
    if (hdr[0] == 'B' && hdr[1] == 'A' && hdr[2] == 'N' && hdr[3] == 'M') {
        /* .banim: 14-byte header, frame 0 follows immediately. */
        if (fread(hdr + 4, 1, BADGE_ANIM_HDR_SIZE - 4, f) != (BADGE_ANIM_HDR_SIZE - 4)) {
            fclose(f);
            httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad header");
            return ESP_FAIL;
        }
        sw = (uint32_t)hdr[6] | ((uint32_t)hdr[7] << 8);
        sh = (uint32_t)hdr[8] | ((uint32_t)hdr[9] << 8);
        off = BADGE_ANIM_HDR_SIZE;
    } else {
        /* .bin: 4-byte lv_img_header_t (cf 5 | pad 3 | res 2 | w 11 | h 11, LE). */
        const uint32_t v = (uint32_t)hdr[0] | ((uint32_t)hdr[1] << 8) |
                           ((uint32_t)hdr[2] << 16) | ((uint32_t)hdr[3] << 24);
        sw = (v >> 10) & 0x7FFu;
        sh = (v >> 21) & 0x7FFu;
        off = 4;
    }
    if (sw == 0 || sh == 0 || sw > 1024 || sh > 1024) {
        fclose(f);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad size");
        return ESP_FAIL;
    }

    const size_t src_bytes = (size_t)sw * sh * 2u;
    uint8_t *src = heap_caps_malloc(src_bytes, MALLOC_CAP_SPIRAM);
    uint8_t *dst = heap_caps_malloc((size_t)THUMB_SIZE * THUMB_SIZE * 2u, MALLOC_CAP_SPIRAM);
    uint8_t *jpg = malloc(24 * 1024);
    if (!src || !dst || !jpg) {
        free(src);
        free(dst);
        free(jpg);
        fclose(f);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "no mem");
        return ESP_FAIL;
    }
    const bool read_ok = (fseek(f, (long)off, SEEK_SET) == 0) &&
                         (fread(src, 1, src_bytes, f) == src_bytes);
    fclose(f);
    if (!read_ok) {
        free(src);
        free(dst);
        free(jpg);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "truncated");
        return ESP_FAIL;
    }

    /* Source pixels use lv_color_t's memory layout (CONFIG_LV_COLOR_16_SWAP=y):
     *   byte0 = green_h(3) | red(5)<<3
     *   byte1 = blue(5)     | green_l(3)<<5
     * The JPEG encoder wants standard RGB565 (red in the high 5 bits), so
     * reorder here; nearest neighbour downscale is enough for a thumbnail. */
    for (uint32_t y = 0; y < THUMB_SIZE; y++) {
        const uint32_t sy = (y * sh) / THUMB_SIZE;
        const uint8_t *srow = src + (size_t)sy * sw * 2u;
        uint8_t *drow = dst + (size_t)y * THUMB_SIZE * 2u;
        for (uint32_t x = 0; x < THUMB_SIZE; x++) {
            const uint32_t sx = (x * sw) / THUMB_SIZE;
            const uint8_t b0 = srow[sx * 2u];
            const uint8_t b1 = srow[sx * 2u + 1u];
            const uint32_t r5 = (b0 >> 3) & 0x1Fu;
            const uint32_t g6 = (((uint32_t)b0 & 0x07u) << 3) | (b1 >> 5);
            const uint32_t bl = b1 & 0x1Fu;
            const uint16_t c = (uint16_t)((r5 << 11) | (g6 << 5) | bl);
            drow[x * 2u] = (uint8_t)(c & 0xFF);
            drow[x * 2u + 1u] = (uint8_t)(c >> 8);
        }
    }
    free(src);

    const int jn = sdgoods_jpeg_encode_rgb565(dst, THUMB_SIZE, THUMB_SIZE, jpg, 24 * 1024);
    free(dst);
    if (jn <= 0) {
        free(jpg);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "encode failed");
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate");
    const esp_err_t err = httpd_resp_send(req, (const char *)jpg, jn);
    free(jpg);
    return err;
}

/* ===========================================================================
 * 启动 / 停止
 * ========================================================================= */

const char *badge_httpd_ssid(void)
{
    return s_ssid;
}

const char *badge_httpd_url(void)
{
    return s_url;
}

bool badge_httpd_running(void)
{
    return s_running;
}

bool badge_httpd_is_sta(void)
{
    return s_sta_state != STA_IDLE;
}

void badge_httpd_tick(void)
{
    if (!s_running) {
        return;
    }
    sta_sync_from_netif();
}

int badge_httpd_sta_state(void)
{
    return s_sta_state;
}

const char *badge_httpd_sta_ip(void)
{
    return s_sta_ip;
}

esp_err_t badge_httpd_reconnect_saved(void)
{
    char ssid[33] = {0};
    if (!nvs_load_str(NVS_KEY_SSID, ssid, sizeof(ssid))) {
        return ESP_ERR_NOT_FOUND;
    }
    char pass[65] = {0};
    (void)nvs_load_str(NVS_KEY_PASS, pass, sizeof(pass));
    return wifi_use_sta(ssid, pass);
}

esp_err_t badge_httpd_wifi_join(const char *ssid, const char *pass)
{
    if (!ssid || !ssid[0]) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_save_str(NVS_KEY_SSID, ssid);
    nvs_save_str(NVS_KEY_PASS, pass ? pass : "");
    return wifi_use_sta(ssid, pass);
}

bool badge_httpd_take_dirty(void)
{
    if (!s_dirty) {
        return false;
    }
    s_dirty = false;
    return true;
}

/* 把射频切成 AP 并起热点（不动 httpd，httpd 与射频模式解耦后可在两种模式间切换）。 */
static esp_err_t ap_radio_up(void)
{
    esp_err_t err = sdgoods_wifi_init();
    if (err != ESP_OK) {
        return err;
    }
    if (!s_ap_netif) {
        /* 只建一次：esp_netif_create_default_wifi_ap() 每次调用都会新建一个 netif，
         * 反复开关热点会持续吃内部 RAM（本工程内部 RAM 很紧，见 main.c 的说明）。 */
        s_ap_netif = esp_netif_create_default_wifi_ap();
    }
    /* ⚠️ 这里**绝不 esp_wifi_stop()**：stop 会把 STA 一起停掉，已连上的路由器连接立刻断，
     * 手机侧表现为「传一半连接被重置」，而且重新开热点还得再 reconnect 一次。
     * esp_wifi_set_mode() 在射频已启动时可以直接在 STA / AP / APSTA 之间切换。
     * 配过路由器（s_sta_ssid 非空）就上 APSTA —— 热点和 STA 并存，关热点也不会断网。 */
    err = esp_wifi_set_mode(s_sta_ssid[0] ? WIFI_MODE_APSTA : WIFI_MODE_AP);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_mode(AP) failed: %s", esp_err_to_name(err));
        return err;
    }

    wifi_config_t wc;
    memset(&wc, 0, sizeof(wc));
    strlcpy((char *)wc.ap.ssid, s_ssid, sizeof(wc.ap.ssid));
    wc.ap.ssid_len = (uint8_t)strlen(s_ssid);
    strlcpy((char *)wc.ap.password, BADGE_AP_PASS, sizeof(wc.ap.password));
    /* 信道 0 = 跟随 STA。APSTA 下 AP 与 STA 必须同信道，否则射频要在两个信道间
     * 分时切换：实测传图只有 8~14 KB/s（/list 一个 550 字节响应都要 25 秒才断连）。
     * 纯 AP 模式下 0 表示自动选一个干净信道。 */
    wc.ap.channel = 0;
    wc.ap.max_connection = 4;
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;
    wc.ap.pmf_cfg.required = false;
    err = esp_wifi_set_config(WIFI_IF_AP, &wc);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_config(AP) failed: %s", esp_err_to_name(err));
        return err;
    }
    if (!s_radio_up) {
        err = esp_wifi_start();
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_start failed: %s", esp_err_to_name(err));
            return err;
        }
        s_radio_up = true;
    }
    s_ap_on = true;
    /* 关掉 modem sleep：默认 WIFI_PS_MIN_MODEM 会让每次 TCP 发送睡到下一个 DTIM，
     * 实测上传 259 KB 要 18 秒、GET /img 直接超时。传图是本应用的主路径，
     * 用「常醒」换带宽（功耗代价只在热点/服务开着时有意义，用户传完就会关）。 */
    (void)esp_wifi_set_ps(WIFI_PS_NONE);
    (void)sdgoods_wifi_apply_tx_power();       /* stop/start 之后要补一次（见 sdgoods_wifi.h） */
    if (s_sta_state == STA_IDLE) {
        snprintf(s_url, sizeof(s_url), "http://192.168.4.1/");
    }
    return ESP_OK;
}

/* 关掉设备热点但**保留网页服务**：STA 已连上路由器时，手机走局域网照样能传图。
 * 为什么值得单独做：配好路由器后热点就没用了，用户会想关掉省电；
 * 如果关热点等于关服务，那就变成「省电就不能传图」。 */
esp_err_t badge_httpd_set_ap(bool on)
{
    if (!s_running) {
        return ESP_ERR_INVALID_STATE;
    }
    if (on == s_ap_on) {
        return ESP_OK;
    }
    if (on) {
        return ap_radio_up();
    }
    if (s_sta_state == STA_IDLE) {
        return ESP_ERR_INVALID_STATE;   /* 没有 STA 可退：关掉热点 = 谁也连不上 */
    }
    const esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err != ESP_OK) {
        return err;
    }
    s_ap_on = false;
    ESP_LOGI(TAG, "AP off, httpd stays on STA (%s)", s_url);
    return ESP_OK;
}

bool badge_httpd_ap_on(void)
{
    return s_ap_on;
}

esp_err_t badge_httpd_start(void)
{
    if (s_running) {
        return ESP_OK;
    }

    esp_err_t err = sdgoods_wifi_init();      /* 确保 NVS / netif / event loop 就绪 */
    if (err != ESP_OK) {
        return err;
    }

    /* SSID 带上 MAC 尾 4 位，多人同时用时不会连错设备 */
    uint8_t mac[6] = {0};
    (void)esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP);
    snprintf(s_ssid, sizeof(s_ssid), "%s-%02X%02X", AP_SSID_PREFIX, mac[4], mac[5]);

    /* ★ 先认凭据再起射频：ap_radio_up() 会按「有没有配过路由器」决定
     * 用 AP 还是 APSTA。以前是先起纯 AP 再补 STA，中间那次 set_mode 会让
     * 驱动把刚连上的 STA 掉一次线（手机侧表现：地址先是对的、几秒后又变回去）。 */
    if (!s_sta_ssid[0]) {
        (void)sta_resolve_cred();
    }

    err = ap_radio_up();
    if (err != ESP_OK) {
        return err;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = 80;
    cfg.stack_size = 8192;
    cfg.max_uri_handlers = 14;
    cfg.lru_purge_enable = true;
    cfg.recv_wait_timeout = 20;
    cfg.send_wait_timeout = 20;
    err = httpd_start(&s_srv, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        (void)esp_wifi_stop();
        (void)esp_wifi_set_mode(WIFI_MODE_STA);
        (void)esp_wifi_start();
        return err;
    }

    ensure_evt_hook();

    static const httpd_uri_t u_wifi  = { .uri = "/wifi",      .method = HTTP_GET,  .handler = h_wifi };
    static const httpd_uri_t u_wifi2 = { .uri = "/wifi",      .method = HTTP_POST, .handler = h_wifi };
    static const httpd_uri_t u_index = { .uri = "/",          .method = HTTP_GET,  .handler = h_index };
    static const httpd_uri_t u_list  = { .uri = "/list",      .method = HTTP_GET,  .handler = h_list };
    static const httpd_uri_t u_up    = { .uri = "/upload",    .method = HTTP_POST, .handler = h_upload };
    static const httpd_uri_t u_del   = { .uri = "/delete",    .method = HTTP_POST, .handler = h_delete };
    static const httpd_uri_t u_iv    = { .uri = "/interval",  .method = HTTP_POST, .handler = h_interval };
    static const httpd_uri_t u_img   = { .uri = "/img",       .method = HTTP_GET,  .handler = h_img };
    static const httpd_uri_t u_thumb = { .uri = "/thumb",     .method = HTTP_GET,  .handler = h_thumb };
    httpd_register_uri_handler(s_srv, &u_wifi);
    httpd_register_uri_handler(s_srv, &u_wifi2);
    httpd_register_uri_handler(s_srv, &u_index);
    httpd_register_uri_handler(s_srv, &u_list);
    httpd_register_uri_handler(s_srv, &u_up);
    httpd_register_uri_handler(s_srv, &u_del);
    httpd_register_uri_handler(s_srv, &u_iv);
    httpd_register_uri_handler(s_srv, &u_img);
    httpd_register_uri_handler(s_srv, &u_thumb);

    s_running = true;

    /* 设备上已经配过 Wi-Fi（驱动 NVS 里有）就沿用，不再让用户重配一次：
     * 连上之后手机和徽章在同一个路由器下，直接用设备 IP 打开网页即可。
     * 连不上也不影响热点，网页里能看到失败原因。 */
    if (s_sta_state == STA_IDLE && sta_resolve_cred()) {
        (void)wifi_use_sta(s_sta_ssid, s_sta_pass);
    }

    /* 抄一次 netif：驱动可能在订阅事件之前就已经拿到 IP 了（见 sta_sync_from_netif） */
    s_last_sync_us = 0;
    sta_sync_from_netif();

    ESP_LOGI(TAG, "AP ready: SSID=%s PASS=%s URL=%s (sta=%d)", s_ssid, BADGE_AP_PASS, s_url, s_sta_state);
    return ESP_OK;
}

void badge_httpd_stop(void)
{
    if (!s_running) {
        return;
    }
    s_running = false;
    s_sta_state = STA_IDLE;
    s_sta_ip[0] = 0;
    s_ap_on = false;
    if (s_srv) {
        httpd_stop(s_srv);
        s_srv = NULL;
    }
    /* 回到平台默认的 STA 模式：不改变平台既有行为，别的页面（WIFI 扫描）照常可用 */
    (void)esp_wifi_disconnect();
    (void)esp_wifi_stop();
    (void)esp_wifi_set_mode(WIFI_MODE_STA);
    (void)esp_wifi_start();
    s_radio_up = true;
    (void)sdgoods_wifi_apply_tx_power();
    ESP_LOGI(TAG, "service stopped, back to STA");
}
