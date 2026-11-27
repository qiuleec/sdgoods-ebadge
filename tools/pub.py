# -*- coding: utf-8 -*-
"""发布命令的 UA 包装：cloudflare 会按 User-Agent 拦掉 Python-urllib 的默认签名。

现象：直接跑 tools/sdgoods_publish.py 会拿到
    HTTP 403 {"title": "Error 1010: Access denied",
              "error_name": "browser_signature_banned"}
看起来像令牌失效，其实是平台前面的 cloudflare 按 UA 把 urllib 的默认头封了
（2026-11-26 实测：同一个令牌换 UA 立刻 200）。

本文件不改 sdgoods_publish.py（它是上游仓库的文件，升级会覆盖），只是：
  1) 给 urllib.request.Request 的构造注入一个正常 UA（已显式指定 UA 的请求不动）；
  2) 原样调用 sdgoods_publish.main(argv)。

用法（参数与 sdgoods_publish.py 完全一致）：
    python tools/pub.py mcp-whoami
    python tools/pub.py mcp-firmwares
    python tools/pub.py mcp-upload --file dist/XXX_app.bin --name ... --category ...
    python tools/pub.py mcp-update <id> --file dist/XXX_app.bin --version 1.0.2

需要环境变量 SDGOODS_API_BASE=https://sdgoods.ai/api 与已保存的 sdg_ 令牌
（python tools/sdgoods_publish.py set-token "sdg_..."）。
"""
import importlib.util
import os
import sys
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
CLI = os.path.join(HERE, "sdgoods_publish.py")

# 任何非 Python-urllib 的 UA 都能过；这里用一个自报家门的、可识别的串。
UA = "sdgoods-publish/1.0 (+https://sdgoods.ai)"


def _patch_user_agent():
    orig_init = urllib.request.Request.__init__

    def init(self, *args, **kwargs):
        headers = kwargs.get("headers") or {}
        names = {k.lower() for k in headers}
        if "user-agent" not in names:
            headers = dict(headers)
            headers["User-Agent"] = UA
        kwargs["headers"] = headers
        return orig_init(self, *args, **kwargs)

    urllib.request.Request.__init__ = init


def main(argv=None):
    if not os.path.isfile(CLI):
        sys.stderr.write(
            "找不到 %s\n"
            "本文件需要与 sdgoods_publish.py 放在同一个 tools/ 目录下。\n" % CLI
        )
        return 2
    _patch_user_agent()
    spec = importlib.util.spec_from_file_location("sdgoods_publish_cli", CLI)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.main(sys.argv[1:] if argv is None else argv)


if __name__ == "__main__":
    sys.exit(main())
