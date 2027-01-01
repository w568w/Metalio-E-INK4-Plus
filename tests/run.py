"""Host checks for web_novel, storage, reader, Linux VM, flasher, and proxy_transport."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys
import xml.etree.ElementTree as ET
import zipfile

parser = argparse.ArgumentParser()
parser.add_argument('--idf', type=Path, help='ESP-IDF directory (optional; defaults to $IDF_PATH)')
parser.add_argument('--linux-image', type=Path)
args = parser.parse_args()
tests = Path(__file__).resolve().parent
repo = tests.parent
app = repo / 'main/business/web_novel'
proxy = repo / 'components/proxy_transport'


def run(*cmd):
    subprocess.run([str(arg) for arg in cmd], check=True)


host = repo / 'build/host-tests'
sd_root = host / 'sdroot'
if sd_root.exists():
    shutil.rmtree(sd_root)
sd_root.mkdir(parents=True, exist_ok=True)

run('cmake', '-S', tests, '-B', host, '-DTEST_SD_ROOT=' + str(sd_root))
run('cmake', '--build', host, '-j', '4')

ran = []
skipped = []

epub = sd_root / 'chapter.epub'
run(host / 'model_test', epub)
with zipfile.ZipFile(epub) as book:
    assert book.namelist()[0] == 'mimetype'
    assert book.testzip() is None
    for name in ['META-INF/container.xml', 'content.opf', 'chapter.xhtml']:
        ET.fromstring(book.read(name))
    assert book.read('img.png') == b'image-bytes'
ran.append('models & EPUB')

run(host / 'files_test', sd_root / 'config.json')
ran.append('web_novel')
run(host / 'sd_data_layout_test')
ran.append('storage')
run(host / 'reader_toc_test')
ran.append('reader TOC')
run(host / 'linux_console_test')
ran.append('Linux console')

image = args.linux_image or repo / 'build/linux-assets/metalio/e-ink/linux/Image'
if image.exists():
    run(host / 'linux_boot_test', image)
    ran.append('Linux VM boot')
else:
    print(f'SKIP linux_boot_test: {image} (run python tests/linux/prepare.py)')
    skipped.append('Linux VM boot')

run('node', tests / 'web_novel/portal_test.js', app / 'web_novel_portal.cc')
ran.append('portal')
run(sys.executable, '-m', 'unittest', tests / 'flash_app_test.py')
ran.append('flasher')
run(sys.executable, proxy / 'tests/integration.py', host / 'proxy_transport_client')
ran.append('Trojan/TLS tunnel')

idf = args.idf or (Path(os.environ['IDF_PATH']) if os.environ.get('IDF_PATH') else None)
if idf:
    idf_host = repo / 'build/proxy-tests-http'
    idf_host.mkdir(parents=True, exist_ok=True)
    with (idf_host / 'test-build.log').open('w') as log:
        subprocess.run(['bash', '-c', '. "$1/export.sh" >/dev/null && shift && exec idf.py "$@"',
            'idf-test', str(idf), '--preview', '-C', str(proxy / 'tests/idf_host'), '-B', str(idf_host),
            '-DSDKCONFIG=' + str(idf_host / 'sdkconfig'), '-DIDF_TARGET=linux', 'build'],
            check=True, stdout=log, stderr=subprocess.STDOUT)
    run(idf_host / 'proxy_http_test.elf')
    ran.append('SDK HTTP')
else:
    print('SKIP proxy_http_test (pass --idf /path/to/esp-idf or set IDF_PATH)')
    skipped.append('SDK HTTP')

summary = 'PASS: ' + ', '.join(ran)
if skipped:
    summary += ' | SKIPPED: ' + ', '.join(skipped)
print(summary)
