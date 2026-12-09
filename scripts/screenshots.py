#!/usr/bin/env python3
"""Regenerate the README images in docs/.

  docs/dashboard-live.png        Live view, replaying the recorded session at 10,000 connections
  docs/dashboard-benchmarks.png  Benchmarks view
  docs/terminal.png              Colored terminal output of tcp_server and load_client

Needs Playwright (pip install playwright) and either Google Chrome or
`playwright install chromium`. Set CHROME=/path/to/chrome to pick a browser.

Usage:  python3 scripts/screenshots.py [--build build]
"""
import argparse
import asyncio
import html
import os
import re
import resource
import subprocess
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DOCS = ROOT / "docs"
DASH = (ROOT / "web" / "dashboard.html").as_uri()


def ansi_to_html(text: str) -> str:
    """Convert the SGR subset our CLI emits (24-bit fg, bold, reset) to spans."""
    out, color, bold = [], None, False
    for part in re.split(r"(\x1b\[[0-9;]*m)", text):
        m = re.fullmatch(r"\x1b\[([0-9;]*)m", part)
        if not m:
            if part:
                style = (f"color:rgb({color});" if color else "") + ("font-weight:700;" if bold else "")
                out.append(f'<span style="{style}">{html.escape(part)}</span>' if style else html.escape(part))
            continue
        codes = [int(c) for c in m.group(1).split(";") if c] or [0]
        i = 0
        while i < len(codes):
            if codes[i] == 0:
                color, bold = None, False
            elif codes[i] == 1:
                bold = True
            elif codes[i] == 38 and i + 4 < len(codes) and codes[i + 1] == 2:
                color = ",".join(map(str, codes[i + 2:i + 5]))
                i += 4
            i += 1
    return "".join(out)


def capture_terminal(build: Path) -> str:
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (hard, hard))
    env = dict(os.environ, FORCE_COLOR="1")
    srv = subprocess.Popen([str(build / "tcp_server"), "--port", "9500", "--io-threads", "4", "--http-port", "9580",
                            "--stats", "1"], stderr=subprocess.PIPE, text=True, env=env)
    time.sleep(0.5)
    cli = subprocess.run([str(build / "load_client"), "--port", "9500", "--conns", "1000", "--threads", "1",
                          "--duration", "2.6", "--warmup", "0.5"], capture_output=True, text=True, env=env)
    time.sleep(0.2)
    srv.send_signal(2)
    server_out = srv.communicate(timeout=20)[1]
    prompt = '<span style="color:#7fd0ff">❯</span> '
    return (f"{prompt}./build/tcp_server --io-threads 4 --http-port 9580 --stats 1\n{ansi_to_html(server_out)}\n"
            f"{prompt}./build/load_client --conns 1000 --duration 2.6\n{ansi_to_html(cli.stdout)}")


TERMINAL_PAGE = """<!DOCTYPE html><html><head><meta charset="utf-8"><style>
body{margin:0;padding:36px;background:radial-gradient(900px 500px at 15% 0%,rgba(127,208,255,.25),transparent 60%),
 radial-gradient(700px 500px at 100% 100%,rgba(58,112,232,.35),transparent 60%),linear-gradient(180deg,#06122b,#081a3d);
 font-family:-apple-system,Inter,sans-serif;display:inline-block}
.win{border-radius:24px;background:rgba(7,18,44,.82);box-shadow:inset 0 1px 0 rgba(255,255,255,.3),inset 0 0 0 1px rgba(165,215,255,.16),0 30px 70px -30px rgba(0,0,0,.9);overflow:hidden}
.bar{display:flex;gap:8px;padding:14px 18px;border-bottom:1px solid rgba(165,215,255,.1)}
.bar i{width:12px;height:12px;border-radius:50%;background:rgba(165,215,255,.25)}
pre{margin:0;padding:18px 24px 22px;font:13.5px/1.24 "DejaVu Sans Mono",ui-monospace,Menlo,monospace;color:#c9d7ea}
</style></head><body><div class="win"><div class="bar"><i></i><i></i><i></i></div><pre>@@BODY@@</pre></div></body></html>"""


async def shoot(build: Path):
    from playwright.async_api import async_playwright
    DOCS.mkdir(exist_ok=True)
    term_html = TERMINAL_PAGE.replace("@@BODY@@", capture_terminal(build))
    async with async_playwright() as p:
        kw = {"args": ["--force-color-profile=srgb"]}
        chrome = os.environ.get("CHROME") or ("/usr/bin/google-chrome" if Path("/usr/bin/google-chrome").exists() else None)
        if chrome:
            kw["executable_path"] = chrome
        browser = await p.chromium.launch(**kw)
        for name, url, w, h in [("dashboard-live.png", DASH + "?at=46#live", 1440, 1240),
                                ("dashboard-benchmarks.png", DASH + "#benchmarks", 1440, 1660)]:
            page = await browser.new_page(viewport={"width": w, "height": h})
            await page.goto(url)
            await page.wait_for_timeout(900)
            await page.screenshot(path=str(DOCS / name))
            await page.close()
            print("wrote", DOCS / name)
        page = await browser.new_page(viewport={"width": 1200, "height": 800}, device_scale_factor=2)
        await page.set_content(term_html)
        await page.locator("body").screenshot(path=str(DOCS / "terminal.png"))
        print("wrote", DOCS / "terminal.png")
        await browser.close()


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("--build", default=str(ROOT / "build"))
    asyncio.run(shoot(Path(ap.parse_args().build)))
