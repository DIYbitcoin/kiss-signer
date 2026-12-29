"""Scheduled check of public links in the reader-facing documentation."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import re
import subprocess
import sys

urls = set()
for path in ("README.md", "docs/guide.html", "docs/index.html", "docs/installer/release-notes.md"):
    text = Path(path).read_text()
    urls.update(re.findall(r'(?:\]\(|href=")(https://[^)"\s#]+)', text))
# GitHub's issue chooser requires sign-in. Social networks commonly block bots.
urls = sorted(u for u in urls if not u.startswith(("https://x.com/", "https://t.me/"))
              and "/issues/new/" not in u)


def check(url):
    result = subprocess.run(["curl", "--location", "--max-redirs", "5", "--proto", "=https",
                             "--silent", "--max-time", "25", "--retry", "1",
                             "--output", "/dev/null", "--write-out", "%{response_code}", url],
                            text=True, capture_output=True)
    code = result.stdout
    if code in ("401", "403", "429"):
        print("Manual check required", code, url)
    elif result.returncode or not code.startswith("2"):
        print("Check failed", code, url)
        return False
    return True


if __name__ == "__main__":
    if not urls:
        sys.exit("No external links found")
    with ThreadPoolExecutor(4) as pool:
        results = list(pool.map(check, urls))
    print(len(urls), "external links checked")
    sys.exit(0 if all(results) else 1)
