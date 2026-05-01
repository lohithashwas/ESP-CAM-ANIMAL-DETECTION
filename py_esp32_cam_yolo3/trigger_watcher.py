import sys
import time
import base64
import os
import threading
import requests
from dotenv import load_dotenv, set_key

# Fix Windows terminal emoji printing
if sys.platform == "win32":
    sys.stdout.reconfigure(encoding='utf-8', line_buffering=True)

# ── Load .env ─────────────────────────────────────────────────
load_dotenv()

# ── Firebase Config ───────────────────────────────────────────
FB_URL    = os.getenv("FIREBASE_URL",
            "https://animal-detection-9c3f0-default-rtdb.asia-southeast1.firebasedatabase.app")
FB_SECRET = os.getenv("FIREBASE_SECRET", "J5cvTqGXX6DwupHDuczOME3qD7oZqol8nM7kfjLf")
AUTH      = f"?auth={FB_SECRET}"

# ── Polling Config ────────────────────────────────────────────
POLL_INTERVAL  = 1.5   # seconds between ESP32-CAM polls
FB_POLL_EVERY  = 5     # check Firebase manual requests every N polls
REQUEST_TIMEOUT = 30   # seconds for HTTP to ESP32-CAM (increased to wait for slow captures)

# ── Stream State ──────────────────────────────────────────────
# We MUST use a session to enable TCP Keep-Alive. The ESP32-CAM only has 5 sockets!
# If we don't use a session, we exhaust all 5 sockets and it stops working after 5 images.
camera_session = requests.Session()
# ─────────────────────────────────────────────────────────────
#  Firebase helpers
# ─────────────────────────────────────────────────────────────
def fb_get(path: str, params: str = "") -> dict | None:
    url = f"{FB_URL}/{path}.json{AUTH}{params}"
    try:
        r = requests.get(url, timeout=10)
        if r.status_code == 200:
            return r.json()
        print(f"  [Firebase] ✘ GET {path} returned {r.status_code}: {r.text}")
    except Exception as e:
        print(f"  [Firebase] ✘ GET {path} error: {e}")
    return None

def fb_patch(path: str, data: dict) -> bool:
    url = f"{FB_URL}/{path}.json{AUTH}"
    try:
        r = requests.patch(url, json=data, timeout=10)
        return r.status_code == 200
    except Exception as e:
        print(f"  [Firebase] ✘ PATCH {path} error: {e}")
        return False

def fb_post(path: str, data: dict) -> str | None:
    url = f"{FB_URL}/{path}.json{AUTH}"
    try:
        r = requests.post(url, json=data, timeout=15)
        if r.status_code == 200:
            return r.json().get("name")
        print(f"  [Firebase] ✘ POST {path} returned {r.status_code}")
    except Exception as e:
        print(f"  [Firebase] ✘ POST {path} error: {e}")
    return None

def push_image(image_bytes: bytes, reading_id: str | None) -> bool:
    """Push a camera_images node with base64 JPEG."""
    b64 = "data:image/jpeg;base64," + base64.b64encode(image_bytes).decode()
    payload = {
        "trigger":    "alert",
        "image_data": b64,
        "confirmed":  False,
        "timestamp":  int(time.time() * 1000),
    }
    if reading_id:
        payload["reading_id"] = reading_id

    push_id = fb_post("camera_images", payload)
    if push_id:
        kb = len(b64) // 1024
        print(f"  [Firebase] ✔ Image saved ({kb} KB) — id: {push_id}")
        return True
    return False

# ─────────────────────────────────────────────────────────────
#  Process pending capture requests
# ─────────────────────────────────────────────────────────────
def process_pending_requests(base_url: str):
    """
    Polls Firebase for capture_requests with status=pending.
    If found, triggers ESP32-CAM capture and uploads result.
    """
    data = fb_get("capture_requests", '&orderBy="$key"&limitToLast=20')
    if not data:
        return

    requests_dict = {k: v for k, v in data.items() if v.get("status") == "pending"}
    
    if not requests_dict:
        return

    # Sort by timestamp to process oldest first
    sorted_reqs = sorted(requests_dict.items(), key=lambda x: x[1].get("timestamp", 0))

    for req_id, req in sorted_reqs:
        trigger_type = req.get("trigger_type", "manual")
        print(f"\n[Watcher] 📷 Processing '{trigger_type}' request (id: {req_id})")

        fb_patch(f"capture_requests/{req_id}", {"status": "processing"})

        try:
            # Try up to 3 times to fetch the image (ESP32-CAMs drop packets often over WiFi!)
            success = False
            for attempt in range(3):
                try:
                    print(f"  [Camera]   Fetching live snapshot from {base_url}/cam-hi.jpg (Attempt {attempt+1}/3)...")
                    r = camera_session.get(f"{base_url}/cam-hi.jpg", timeout=REQUEST_TIMEOUT)
                    
                    if r.status_code != 200:
                        raise Exception(f"HTTP {r.status_code}")
                        
                    img_bytes = r.content
                    print(f"  [Camera]   ✔ Image fetched — {len(img_bytes)//1024} KB")
                    success = True
                    break  # Success, exit the retry loop
                except Exception as e:
                    print(f"  [Camera]   ✘ Retryable Error: {e}")
                    time.sleep(1) # wait a second before retrying
                    
            if not success:
                raise Exception("Failed to fetch image after 3 attempts.")
                
            b64 = "data:image/jpeg;base64," + base64.b64encode(img_bytes).decode()
            
            payload = {
                "trigger":    trigger_type,
                "image_data": b64,
                "confirmed":  False,
                "timestamp":  int(time.time() * 1000),
            }
            if req.get("reading_id"):
                payload["reading_id"] = req.get("reading_id")

            img_id = fb_post("camera_images", payload)
            fb_patch(f"capture_requests/{req_id}", {
                "status":   "done",
                "image_id": img_id,
            })
            print(f"  [Firebase] ✔ Done — image id: {img_id}")
        except Exception as e:
            print(f"  [Camera] ✘ Error: {e}")
            fb_patch(f"capture_requests/{req_id}", {"status": "failed", "error": str(e)})
            continue

def get_ip() -> str:
    if len(sys.argv) > 1:
        ip = sys.argv[1]
        set_key('.env', 'ESP32_CAM_IP', ip)
        return ip
    ip = os.getenv("ESP32_CAM_IP")
    if ip:
        print(f"[Config] Using ESP32_CAM_IP from .env: {ip}")
        return ip
    print("Usage: python trigger_watcher.py <ESP32_CAM_IP>")
    print("Example: python trigger_watcher.py 192.168.1.100")
    sys.exit(1)

# ─────────────────────────────────────────────────────────────
def main():
    ip       = get_ip()
    base_url = f"http://{ip}"

    print(f"\n{'='*57}")
    print(f"  🐾 Animal Detection Watcher")
    print(f"  ESP32-CAM  : {base_url}")
    print(f"  Firebase   : {FB_URL}")
    print(f"  Polling    : every {POLL_INTERVAL}s")
    print(f"{'='*57}\n")

    poll_cycle  = 0

    try:
        while True:
            poll_cycle += 1
            
            if poll_cycle % 10 == 0:
                print(f"[Poll #{poll_cycle}] Heartbeat... watching Firebase for requests.")

            # ── Check Firebase for pending capture requests ────
            process_pending_requests(base_url)

            time.sleep(POLL_INTERVAL)
    except KeyboardInterrupt:
        print("\n[Watcher] Stopped.")

if __name__ == "__main__":
    main()
