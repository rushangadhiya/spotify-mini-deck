#!/usr/bin/env python3
"""Run locally with Python 3. No packages, client secret, or third-party token sites."""
import base64
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import json
import os
from pathlib import Path
import secrets
import time
from urllib.parse import parse_qs, urlencode, urlsplit
from urllib.request import Request, urlopen
from urllib.error import HTTPError, URLError
import webbrowser


def main():
    target = Path(__file__).resolve().parent / 'spotify-token.local.json'
    if target.exists():
        raise SystemExit('Move/delete spotify-token.local.json before generating another token.')
    client_id = input('Spotify app client ID: ').strip()
    if len(client_id) != 32 or any(c not in '0123456789abcdefABCDEF' for c in client_id):
        raise SystemExit('Expected the 32-character hexadecimal Spotify client ID.')
    controls = input('Authorize play/pause/skip controls too? [y/N]: ').strip().lower() == 'y'
    scope = 'user-read-currently-playing'
    if controls:
        scope += ' user-modify-playback-state'
    redirect = 'http://127.0.0.1:8765/callback'
    verifier = secrets.token_urlsafe(64)
    challenge = base64.urlsafe_b64encode(hashlib.sha256(verifier.encode()).digest()).rstrip(b'=').decode()
    state = secrets.token_urlsafe(32)
    result = {}

    class Callback(BaseHTTPRequestHandler):
        def log_message(self, *_args):
            pass  # Authorization codes must not appear in access logs.

        def do_GET(self):
            parts = urlsplit(self.path)
            if parts.path != '/callback':
                self.send_error(404)
                return
            query = parse_qs(parts.query)
            if not secrets.compare_digest(query.get('state', [''])[0], state):
                self.send_error(400, 'Invalid state')
                return
            result.update({k: v[0] for k, v in query.items()})
            self.send_response(200)
            self.send_header('Content-Type', 'text/plain; charset=utf-8')
            self.send_header('Cache-Control', 'no-store')
            self.end_headers()
            self.wfile.write(b'Authorization returned. Check the local terminal; you may close this tab.')

    url = 'https://accounts.spotify.com/authorize?' + urlencode({
        'client_id': client_id, 'response_type': 'code', 'redirect_uri': redirect,
        'scope': scope, 'state': state, 'code_challenge_method': 'S256',
        'code_challenge': challenge, 'show_dialog': 'true'})
    print('Register this exact redirect URI in your Spotify app first: ' + redirect)
    input('Press Enter when the redirect URI is saved...')
    with HTTPServer(('127.0.0.1', 8765), Callback) as server:
        server.timeout = 1
        print('Opening Spotify authorization in your browser. Waiting up to 5 minutes.')
        if not webbrowser.open(url):
            print('Open this authorization URL locally:\n' + url)
        deadline = time.monotonic() + 300
        while not result and time.monotonic() < deadline:
            server.handle_request()
    if not result.get('code'):
        raise SystemExit('Authorization declined or timed out. No token saved.')
    body = urlencode({'grant_type': 'authorization_code', 'code': result['code'],
                      'redirect_uri': redirect, 'client_id': client_id,
                      'code_verifier': verifier}).encode()
    req = Request('https://accounts.spotify.com/api/token', data=body,
                  headers={'Content-Type': 'application/x-www-form-urlencoded'})
    try:
        with urlopen(req, timeout=20) as response:  # Default verified TLS
            token = json.load(response)
    except HTTPError as exc:
        raise SystemExit(f'Spotify token exchange HTTP {exc.code}. Retry authorization; no token saved.')
    except URLError:
        raise SystemExit('TLS/network failure. Check Python CA certificates and internet; do not disable TLS verification.')
    if not token.get('refresh_token'):
        raise SystemExit('Spotify returned no refresh token. No token saved.')
    fd = os.open(target, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600)
    with os.fdopen(fd, 'w') as f:
        json.dump({'client_id': client_id, 'refresh_token': token['refresh_token'],
                   'scope': token.get('scope', scope)}, f, indent=2)
        f.write('\n')
    print('Saved spotify-token.local.json beside this script (owner-only permissions).')
    print('Copy its client_id and refresh_token into Config.h locally. Do not paste them into chat.')
    print('Increment TOKEN_CONFIG_VERSION if replacing an existing token; delete the JSON after copying.')


if __name__ == '__main__':
    main()
