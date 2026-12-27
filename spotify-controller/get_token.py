"""One-time Spotify login. Prints the refresh token for the ESP32 sketch."""
import base64
import json
import secrets
import urllib.parse
import urllib.request
import webbrowser
from getpass import getpass
from http.server import BaseHTTPRequestHandler, HTTPServer

REDIRECT = "http://127.0.0.1:8888/callback"
SCOPES = "user-read-currently-playing user-read-playback-state user-modify-playback-state"

client_id = input("Client ID: ").strip()
client_secret = getpass("Client secret (hidden as you type): ").strip()
state = secrets.token_urlsafe(16)
result = {}


class Handler(BaseHTTPRequestHandler):
    def do_GET(self):
        query = urllib.parse.parse_qs(urllib.parse.urlparse(self.path).query)
        if query.get("state", [""])[0] == state:
            result["code"] = query.get("code", [None])[0]
            result["done"] = True
        self.send_response(200)
        self.end_headers()
        self.wfile.write(b"Done. Go back to Terminal.")

    def log_message(self, *args):
        pass


url = "https://accounts.spotify.com/authorize?" + urllib.parse.urlencode({
    "client_id": client_id,
    "response_type": "code",
    "redirect_uri": REDIRECT,
    "scope": SCOPES,
    "state": state,
})

server = HTTPServer(("127.0.0.1", 8888), Handler)
print("Opening your browser. If nothing happens, open this:\n" + url)
webbrowser.open(url)
while not result.get("done"):
    server.handle_request()

if not result.get("code"):
    raise SystemExit("Spotify login was not approved.")

basic = base64.b64encode(f"{client_id}:{client_secret}".encode()).decode()
request = urllib.request.Request(
    "https://accounts.spotify.com/api/token",
    data=urllib.parse.urlencode({
        "grant_type": "authorization_code",
        "code": result["code"],
        "redirect_uri": REDIRECT,
    }).encode(),
    headers={"Authorization": "Basic " + basic},
)
with urllib.request.urlopen(request) as response:
    print("\nREFRESH TOKEN:\n" + json.load(response)["refresh_token"])