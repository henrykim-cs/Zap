"""Embed JSON data into web/dashboard.html.

The dashboard is one self-contained file (it is also compiled into
tcp_server), so its data lives in <script type="application/json"> blocks:

  <script id="bench-data"  type="application/json">...</script>   results.json
  <script id="replay-data" type="application/json">...</script>   a recorded /api/stats session
"""
import json
import re
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
DASHBOARD = ROOT / "web" / "dashboard.html"


def inject(block_id: str, data, html_path: Path = DASHBOARD) -> bool:
    html = html_path.read_text(encoding="utf-8")
    # "</" inside a <script> block would end it early; JSON allows the escape.
    payload = json.dumps(data, separators=(",", ":")).replace("</", "<\\/")
    pattern = re.compile(r'(<script id="%s" type="application/json">)(.*?)(</script>)' % re.escape(block_id), re.S)
    new, n = pattern.subn(lambda m: m.group(1) + payload + m.group(3), html, count=1)
    if n != 1:
        print(f"warning: {html_path} has no <script id=\"{block_id}\"> block; data not embedded")
        return False
    html_path.write_text(new, encoding="utf-8")
    shown = html_path.relative_to(ROOT) if html_path.resolve().is_relative_to(ROOT) else html_path
    print(f"embedded {block_id} ({len(payload) / 1024:.1f} KiB) into {shown}"
          " -- rebuild to update the copy served by tcp_server")
    return True
