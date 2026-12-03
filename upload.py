import hashlib
import json
import mimetypes
import os
import ssl
import sys
import time
import traceback
import urllib.request
import uuid

base_dir = os.path.dirname(os.path.abspath(__file__))
log_path = os.path.join(base_dir, 'upload_debug.log')
hash_cache_path = os.path.join(base_dir, 'upload_hash_cache.json')


def log_debug(msg):
    try:
        timestamp = time.strftime('%Y-%m-%d %H:%M:%S')
        with open(log_path, 'a', encoding='utf-8') as lf:
            lf.write(f'[{timestamp}] {msg}\n')
    except Exception:
        pass


def load_hash_cache():
    try:
        if os.path.isfile(hash_cache_path):
            with open(hash_cache_path, 'r', encoding='utf-8') as f:
                data = json.load(f)
                if isinstance(data, dict):
                    return data
    except Exception:
        pass
    return {}


def save_hash_cache(cache):
    try:
        with open(hash_cache_path, 'w', encoding='utf-8') as f:
            json.dump(cache, f, indent=2, ensure_ascii=False)
    except Exception:
        pass


def verify_uploaded_url(url, ctx):
    """Verify the uploaded image URL actually returns non-empty image bytes (not a 0-byte Catbox file)."""
    try:
        req = urllib.request.Request(
            url,
            headers={
                'User-Agent': 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36',
                'Range': 'bytes=0-63',
            },
            method='GET',
        )
        with urllib.request.urlopen(req, context=ctx, timeout=15) as r:
            cl = r.headers.get('Content-Length')
            data = r.read(64)
            if r.status in (200, 206) and len(data) >= 8 and cl != '0':
                return True
            log_debug(f'URL verification failed for {url!r}: status={r.status}, cl={cl}, bytes={len(data)}')
    except Exception as e:
        log_debug(f'URL verification error for {url!r}: {e}')
    return False


def build_multipart(fields, file_field, filename, content_type, file_data):
    boundary = '----WebKitFormBoundary' + uuid.uuid4().hex
    parts = []
    for k, v in fields.items():
        parts.append(
            f'--{boundary}\r\n'
            f'Content-Disposition: form-data; name="{k}"\r\n\r\n'
            f'{v}\r\n'.encode('utf-8')
        )
    parts.append(
        f'--{boundary}\r\n'
        f'Content-Disposition: form-data; name="{file_field}"; filename="{filename}"\r\n'
        f'Content-Type: {content_type}\r\n\r\n'.encode('utf-8')
    )
    parts.append(file_data)
    parts.append(f'\r\n--{boundary}--\r\n'.encode('utf-8'))
    return boundary, b''.join(parts)


def upload_to_catbox(filename, content_type, file_data, ctx):
    url = 'https://catbox.moe/user/api.php'
    boundary, body = build_multipart(
        {'reqtype': 'fileupload'},
        'fileToUpload',
        filename,
        content_type,
        file_data,
    )
    req = urllib.request.Request(
        url,
        data=body,
        headers={
            'Content-Type': f'multipart/form-data; boundary={boundary}',
            'Content-Length': str(len(body)),
            'User-Agent': 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36',
            'Accept': '*/*',
            'Origin': 'https://catbox.moe',
            'Referer': 'https://catbox.moe/',
        },
        method='POST',
    )
    with urllib.request.urlopen(req, context=ctx, timeout=20) as response:
        result = response.read().decode('utf-8', 'ignore').strip()
        log_debug(f'Catbox status={response.status}, result={result!r}')
        if response.status == 200 and result.startswith('http') and ' ' not in result:
            if verify_uploaded_url(result, ctx):
                return result
    return None


def upload_to_litterbox(filename, content_type, file_data, ctx):
    url = 'https://litterbox.catbox.moe/resources/internals/api.php'
    boundary, body = build_multipart(
        {'reqtype': 'fileupload', 'time': '72h'},
        'fileToUpload',
        filename,
        content_type,
        file_data,
    )
    req = urllib.request.Request(
        url,
        data=body,
        headers={
            'Content-Type': f'multipart/form-data; boundary={boundary}',
            'Content-Length': str(len(body)),
            'User-Agent': 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/124.0.0.0 Safari/537.36',
            'Accept': '*/*',
            'Origin': 'https://litterbox.catbox.moe',
            'Referer': 'https://litterbox.catbox.moe/',
        },
        method='POST',
    )
    with urllib.request.urlopen(req, context=ctx, timeout=20) as response:
        result = response.read().decode('utf-8', 'ignore').strip()
        log_debug(f'Litterbox status={response.status}, result={result!r}')
        if response.status == 200 and result.startswith('http') and ' ' not in result:
            if verify_uploaded_url(result, ctx):
                return result
    return None


def upload_to_0x0(filename, content_type, file_data, ctx):
    url = 'https://0x0.st'
    boundary, body = build_multipart(
        {},
        'file',
        filename,
        content_type,
        file_data,
    )
    req = urllib.request.Request(
        url,
        data=body,
        headers={
            'Content-Type': f'multipart/form-data; boundary={boundary}',
            'Content-Length': str(len(body)),
            'User-Agent': 'foo_discord_rich/2.0.2',
            'Accept': '*/*',
        },
        method='POST',
    )
    with urllib.request.urlopen(req, context=ctx, timeout=20) as response:
        result = response.read().decode('utf-8', 'ignore').strip()
        log_debug(f'0x0.st status={response.status}, result={result!r}')
        if response.status == 200 and result.startswith('http') and ' ' not in result:
            if verify_uploaded_url(result, ctx):
                return result
    return None


def main():
    try:
        raw_argv = sys.argv[1:]
        raw_stdin = b''
        if len(sys.argv) >= 2 and sys.argv[1].strip():
            image_path = sys.argv[1].strip().strip('"')
        else:
            raw_stdin = sys.stdin.buffer.read()
            image_path = raw_stdin.decode('utf-8', 'ignore').strip().strip('"')

        log_debug(f'Called with argv={raw_argv!r}, stdin={raw_stdin!r}, parsed_path={image_path!r}')

        if not image_path or not os.path.isfile(image_path):
            log_debug(f'File not found: {image_path!r}')
            sys.exit(1)

        with open(image_path, 'rb') as f:
            file_data = f.read()

        if len(file_data) < 16:
            log_debug(f'File is empty or too small ({len(file_data)} bytes): {image_path!r}')
            sys.exit(1)

        ctx = ssl._create_unverified_context()

        # Check SHA-256 hash cache first and verify URL is still alive and non-empty
        file_hash = hashlib.sha256(file_data).hexdigest()
        hash_cache = load_hash_cache()
        cached_url = hash_cache.get(file_hash)
        if cached_url and isinstance(cached_url, str) and cached_url.startswith('http'):
            if verify_uploaded_url(cached_url, ctx):
                log_debug(f'Hash cache hit ({file_hash[:12]}): {cached_url!r}')
                print(cached_url)
                sys.exit(0)
            else:
                log_debug(f'Purging invalid/0-byte cached URL ({file_hash[:12]}): {cached_url!r}')
                hash_cache.pop(file_hash, None)
                save_hash_cache(hash_cache)

        filename = os.path.basename(image_path)
        root, ext = os.path.splitext(filename)
        if ext.lower() == '.jpeg':
            filename = root + '.jpg'
        elif not ext:
            filename = filename + '.jpg'

        content_type, _ = mimetypes.guess_type(filename)
        if not content_type:
            content_type = 'image/jpeg'

        # 1. Try Catbox.moe (up to 2 attempts)
        for attempt in range(1, 3):
            try:
                result = upload_to_catbox(filename, content_type, file_data, ctx)
                if result:
                    hash_cache[file_hash] = result
                    save_hash_cache(hash_cache)
                    print(result)
                    sys.exit(0)
            except Exception as e:
                log_debug(f'Catbox attempt {attempt} error: {e}')
            if attempt < 2:
                time.sleep(1)

        # 2. Fallback to Litterbox (Catbox 72h host, do not save permanently in hash cache)
        try:
            result = upload_to_litterbox(filename, content_type, file_data, ctx)
            if result:
                print(result)
                sys.exit(0)
        except Exception as e:
            log_debug(f'Litterbox fallback error: {e}')

        # 3. Fallback to 0x0.st
        try:
            result = upload_to_0x0(filename, content_type, file_data, ctx)
            if result:
                hash_cache[file_hash] = result
                save_hash_cache(hash_cache)
                print(result)
                sys.exit(0)
        except Exception as e:
            log_debug(f'0x0.st fallback error: {e}')

        log_debug('All upload attempts failed')
        sys.exit(1)
    except Exception:
        log_debug(f'Exception: {traceback.format_exc()}')
        sys.exit(1)


if __name__ == '__main__':
    main()
