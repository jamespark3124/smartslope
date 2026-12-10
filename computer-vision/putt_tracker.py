#!/usr/bin/env python3
"""
Putting-green ball tracker.

Pipeline:
  iPhone video -> homography to top-down 8x10 ft canvas -> white-ball detection
  -> Kalman tracking -> putt state machine -> JSON storage -> projector render

Setup / run:
  pip install opencv-python numpy
  python putt_tracker.py --source 0 --calibrate      # click 4 green corners, then the cup
  python putt_tracker.py --source 0 --calib-proj     # align projector image to the green
  python putt_tracker.py --source 0                  # run
  python putt_tracker.py --source test.mov           # replay a recording

Keys (run mode): q quit | c simulate cup sensor | r reset | f toggle projector fullscreen
                 0 all stages | 1-7 single stage | p save snapshots of all stages

Cup sensor: send any UDP datagram to port 5005 (e.g. from an ESP32) when the ball drops.
Coordinates: origin = top-left corner of the green, x right, y down, units = feet.
"""
import argparse
import json
import socket
import threading
import time
from dataclasses import dataclass
from datetime import datetime
from enum import Enum, auto
from math import hypot
from pathlib import Path

import cv2
import numpy as np


# --------------------------------------------------------------------------- config
@dataclass
class Cfg:
    green_w_ft: float = 4.0
    green_l_ft: float = 8.0
    px_per_ft: int = 100             # top-down canvas resolution (ball ~ 14 px wide)
    ball_diam_ft: float = 1.68 / 12  # regulation golf ball
    cup_diam_ft: float = 4.25 / 12

    # adaptive white detection: ball must be brighter and less saturated than the local mat
    v_floor: int = 110
    bright_margin: float = 1.3       # ball V >= margin * local mat V
    white_rel: float = 0.5           # ball S <= white_rel * local mat S (+15)
    start_zone_frac: float = 1 / 3   # putts may only start in the bottom third of the top-down view
    min_circularity: float = 0.45    # low-ish to tolerate motion blur

    rest_secs: float = 0.6           # ball must sit still this long to arm a putt
    stop_secs: float = 0.75          # ball still this long after moving -> putt over
    lost_secs: float = 1.0           # no detection this long -> putt over
    armed_timeout: float = 10.0      # ball vanished while armed (picked up)
    start_move_ft: float = 0.15      # movement from start spot that begins a putt
    show_secs: float = 6.0           # how long the result stays on the projector

    udp_port: int = 5005
    out_dir: str = "putts"
    calib_file: str = "calibration.json"
    proj_file: str = "proj_calib.json"

    @property
    def W(self): return int(self.green_w_ft * self.px_per_ft)

    @property
    def H(self): return int(self.green_l_ft * self.px_per_ft)

    @property
    def ball_r_px(self): return self.ball_diam_ft * self.px_per_ft / 2


# --------------------------------------------------------------------------- calibration
def click_points(win, img, n, prompt):
    pts = []

    def cb(e, x, y, f, p):
        if e == cv2.EVENT_LBUTTONDOWN and len(pts) < n:
            pts.append((x, y))

    cv2.namedWindow(win)
    cv2.setMouseCallback(win, cb)
    while len(pts) < n:
        vis = img.copy()
        for p in pts:
            cv2.circle(vis, p, 6, (0, 0, 255), -1)
        cv2.putText(vis, f"{prompt} ({len(pts)}/{n})", (10, 30),
                    cv2.FONT_HERSHEY_SIMPLEX, 0.8, (0, 255, 255), 2)
        cv2.imshow(win, vis)
        if cv2.waitKey(20) & 0xFF == ord("q"):
            raise SystemExit("calibration aborted")
    cv2.destroyWindow(win)
    return pts


def calibrate(cap, cfg):
    ok, frame = cap.read()
    if not ok:
        raise SystemExit("could not read a frame from the source")
    corners = click_points("calibrate", frame, 4,
                           "Click green corners: TL, TR, BR, BL")
    M = cv2.getPerspectiveTransform(np.float32(corners), canvas_corners(cfg))
    top = cv2.warpPerspective(frame, M, (cfg.W, cfg.H))
    cup = click_points("calibrate-cup", top, 1, "Click the center of the cup")[0]
    data = {"corners": corners, "cup_px": cup}
    Path(cfg.calib_file).write_text(json.dumps(data, indent=2))
    print(f"saved {cfg.calib_file}")


def load_calibration(cfg):
    p = Path(cfg.calib_file)
    if not p.exists():
        raise SystemExit("no calibration found; run with --calibrate first")
    d = json.loads(p.read_text())
    M = cv2.getPerspectiveTransform(np.float32(d["corners"]), canvas_corners(cfg))
    return M, tuple(d["cup_px"])


def canvas_corners(cfg):
    return np.float32([[0, 0], [cfg.W, 0], [cfg.W, cfg.H], [0, cfg.H]])


def default_quad(cfg, proj_size):
    w, h = proj_size
    s = min(w / cfg.W, h / cfg.H) * 0.9
    ox, oy = (w - cfg.W * s) / 2, (h - cfg.H * s) / 2
    return np.float32([[ox, oy], [ox + cfg.W * s, oy], [ox + cfg.W * s, oy + cfg.H * s],
                       [ox, oy + cfg.H * s]])


def calibrate_projector(cfg, proj_size):
    """Drag the 4 corners of the projected rectangle onto the physical green corners."""
    quad = default_quad(cfg, proj_size)
    st = {"drag": None, "fs": False}

    def cb(e, x, y, f, p):
        if e == cv2.EVENT_LBUTTONDOWN:
            d = np.hypot(*(quad - [x, y]).T)
            if d.min() < 60:
                st["drag"] = int(d.argmin())
        elif e == cv2.EVENT_MOUSEMOVE and st["drag"] is not None:
            quad[st["drag"]] = (x, y)
        elif e == cv2.EVENT_LBUTTONUP:
            st["drag"] = None

    cv2.namedWindow("projector", cv2.WINDOW_NORMAL)
    cv2.setMouseCallback("projector", cb)
    while True:
        img = np.zeros((proj_size[1], proj_size[0], 3), np.uint8)
        cv2.polylines(img, [quad.astype(np.int32)], True, (0, 255, 255), 3)
        for q in quad:
            cv2.circle(img, tuple(int(v) for v in q), 14, (0, 0, 255), -1)
        cv2.putText(img, "drag corners onto green | f fullscreen | s save | q quit",
                    (30, 50), cv2.FONT_HERSHEY_SIMPLEX, 1, (255, 255, 255), 2)
        cv2.imshow("projector", img)
        k = cv2.waitKey(20) & 0xFF
        if k == ord("f"):
            st["fs"] = not st["fs"]
            set_fullscreen("projector", st["fs"])
        elif k == ord("s"):
            Path(cfg.proj_file).write_text(json.dumps(quad.tolist()))
            print(f"saved {cfg.proj_file}")
            break
        elif k == ord("q"):
            break


def load_projector_matrix(cfg, proj_size):
    p = Path(cfg.proj_file)
    quad = np.float32(json.loads(p.read_text())) if p.exists() else default_quad(cfg, proj_size)
    return cv2.getPerspectiveTransform(canvas_corners(cfg), quad)


def set_fullscreen(win, on):
    cv2.setWindowProperty(win, cv2.WND_PROP_FULLSCREEN,
                          cv2.WINDOW_FULLSCREEN if on else cv2.WINDOW_NORMAL)


# --------------------------------------------------------------------------- detection
class BallDetector:
    def __init__(self, cfg):
        self.cfg = cfg
        r = cfg.ball_r_px
        self.min_area = np.pi * (0.5 * r) ** 2
        self.max_area = np.pi * (1.8 * r) ** 2 * 1.7   # extra room for motion blur
        self.k = cv2.getStructuringElement(cv2.MORPH_ELLIPSE, (3, 3))
        self.dbg = {}

    def detect(self, top, ref=None, gate=None, ymin=None, exclude=(), relaxed=False):
        """relaxed: tolerate motion-blur streaks. ymin: ignore blobs above this y (start zone).
        exclude: resting balls to ignore. Sets self.valid = all ball-like blobs (pre-filter)."""
        c = self.cfg
        hsv = cv2.cvtColor(top, cv2.COLOR_BGR2HSV)
        S, V = hsv[..., 1].astype(np.float32), hsv[..., 2].astype(np.float32)
        bgS, bgV = cv2.blur(S, (61, 61)), cv2.blur(V, (61, 61))
        ok = (V >= np.maximum(c.v_floor, np.minimum(235, c.bright_margin * bgV))) & \
             (S <= np.minimum(110, c.white_rel * bgS + 15))
        mask = ok.astype(np.uint8) * 255
        self.dbg = {"raw": mask.copy(), "recs": [], "ref": ref, "gate": gate}
        mask = cv2.morphologyEx(mask, cv2.MORPH_OPEN, self.k)
        mask = cv2.morphologyEx(mask, cv2.MORPH_CLOSE, self.k)
        self.dbg["clean"] = mask
        min_circ = 0.2 if relaxed else c.min_circularity
        max_area = self.max_area * (3 if relaxed else 1)
        cnts, _ = cv2.findContours(mask, cv2.RETR_EXTERNAL, cv2.CHAIN_APPROX_SIMPLE)
        cands = []
        for cnt in cnts:
            a = cv2.contourArea(cnt)
            rec = {"cnt": cnt, "status": ""}
            if not self.min_area < a < max_area:
                if a >= 0.2 * self.min_area:
                    rec["status"] = f"area {a:.0f}"
                    self.dbg["recs"].append(rec)
                continue
            per = cv2.arcLength(cnt, True)
            circ = 4 * np.pi * a / (per * per) if per > 0 else 0
            if circ < min_circ:
                rec["status"] = f"circ {circ:.2f}"
                self.dbg["recs"].append(rec)
                continue
            rec["status"] = f"ok {circ:.2f}"
            self.dbg["recs"].append(rec)
            m = cv2.moments(cnt)
            cands.append((m["m10"] / m["m00"], m["m01"] / m["m00"], circ, rec))
        self.valid = [(q[0], q[1]) for q in cands]
        kept = []
        for q in cands:
            if any(hypot(q[0] - e[0], q[1] - e[1]) < 2.5 * c.ball_r_px for e in exclude):
                q[3]["status"] = "parked"
            elif ymin is not None and q[1] < ymin:
                q[3]["status"] = "outside start zone"
            elif ref is not None and hypot(q[0] - ref[0], q[1] - ref[1]) > gate:
                q[3]["status"] = "outside gate"
            else:
                kept.append(q)
        if ref is not None:
            kept.sort(key=lambda q: hypot(q[0] - ref[0], q[1] - ref[1]))
        else:
            kept.sort(key=lambda q: -q[2])
        if kept:
            kept[0][3]["status"] += " PICK"
        return ((kept[0][0], kept[0][1]) if kept else None), mask


class BallKF:
    """Constant-velocity Kalman filter in canvas pixels."""

    def __init__(self):
        kf = cv2.KalmanFilter(4, 2)
        kf.measurementMatrix = np.float32([[1, 0, 0, 0], [0, 1, 0, 0]])
        kf.processNoiseCov = np.diag([1, 1, 600, 600]).astype(np.float32)
        kf.measurementNoiseCov = np.eye(2, dtype=np.float32) * 4
        kf.errorCovPost = np.eye(4, dtype=np.float32) * 10
        self.kf = kf

    def init(self, x, y):
        self.kf.statePost = np.float32([[x], [y], [0], [0]])

    def predict(self, dt):
        self.kf.transitionMatrix = np.float32([[1, 0, dt, 0], [0, 1, 0, dt],
                                               [0, 0, 1, 0], [0, 0, 0, 1]])
        p = self.kf.predict().ravel()
        return float(p[0]), float(p[1])

    def correct(self, x, y):
        s = self.kf.correct(np.float32([[x], [y]])).ravel()
        return float(s[0]), float(s[1])

    @property
    def speed(self):
        s = self.kf.statePost.ravel()
        return hypot(float(s[2]), float(s[3]))


# --------------------------------------------------------------------------- putt storage
class Putt:
    def __init__(self, t0):
        self.t0 = t0
        self.pts = []          # (t, x_px, y_px)
        self.result = None

    def add(self, t, pos):
        self.pts.append((t, pos[0], pos[1]))

    def xy(self):
        return [(p[1], p[2]) for p in self.pts]

    def save(self, cfg):
        Path(cfg.out_dir).mkdir(exist_ok=True)
        name = datetime.now().strftime("putt_%Y%m%d_%H%M%S.json")
        ppf = cfg.px_per_ft
        data = {
            "result": self.result,
            "units": "feet, origin top-left of green, x right, y down",
            "duration_s": self.pts[-1][0] - self.t0 if self.pts else 0,
            "path": [{"t": round(t - self.t0, 4), "x": round(x / ppf, 4), "y": round(y / ppf, 4)}
                     for t, x, y in self.pts],
        }
        (Path(cfg.out_dir) / name).write_text(json.dumps(data, indent=2))
        print(f"saved {name} ({self.result}, {len(self.pts)} pts)")


# --------------------------------------------------------------------------- cup sensor
class CupSensor:
    """UDP listener (any datagram = ball in cup). trigger() lets the keyboard simulate it."""

    def __init__(self, port):
        self.evt = threading.Event()
        self.port = port

    def start(self):
        threading.Thread(target=self._listen, daemon=True).start()

    def _listen(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind(("0.0.0.0", self.port))
        while True:
            s.recvfrom(64)
            self.evt.set()

    def trigger(self):
        self.evt.set()

    def poll(self):
        hit = self.evt.is_set()
        self.evt.clear()
        return hit


# --------------------------------------------------------------------------- tracking logic
class State(Enum):
    IDLE = auto()       # looking for a stationary ball
    ARMED = auto()      # ball at rest, waiting for putt to start
    TRACKING = auto()
    SHOWING = auto()    # putt finished; result on display


class RestMonitor:
    """How long has the ball stayed within tol px of an anchor?"""

    def __init__(self, tol):
        self.tol, self.anchor, self.since = tol, None, None

    def update(self, pos, t):
        if self.anchor is None or hypot(pos[0] - self.anchor[0], pos[1] - self.anchor[1]) > self.tol:
            self.anchor, self.since = pos, t

    def rest_time(self, t):
        return 0.0 if self.since is None else t - self.since

    def reset(self):
        self.anchor = self.since = None


class PuttTracker:
    def __init__(self, cfg, cup_px):
        self.cfg, self.cup_px = cfg, cup_px
        self.det, self.kf = BallDetector(cfg), BallKF()
        self.mon = RestMonitor(0.05 * cfg.px_per_ft)
        self.mask = None
        self.last_t = None
        self.reset()

    def reset(self, clear=True):
        """clear=False keeps the last putt's trail on display until the next putt is hit."""
        self.state = State.IDLE
        if clear:
            self.putt = None
        self.pos = None
        self.start_px = None
        self.result = None
        self.lost_since = None
        self.parked = []
        self.miss = 0
        self.last_seen = 0.0
        self.show_until = 0.0
        self.mon.reset()

    def finish(self, t, result):
        if result == "holed":
            self.putt.add(t, self.cup_px)
        self.putt.result = self.result = result
        self.putt.save(self.cfg)
        self.state = State.SHOWING
        self.show_until = t + self.cfg.show_secs

    def update(self, top, t, cup_hit):
        c, ppf = self.cfg, self.cfg.px_per_ft
        dt = 1 / 30 if self.last_t is None else max(t - self.last_t, 1e-3)
        self.last_t = t
        zone_y = c.H * (1 - c.start_zone_frac)

        if self.state == State.SHOWING:
            if t >= self.show_until:
                self.reset(clear=False)
            return

        if self.state == State.IDLE:
            d = None
            if self.mon.anchor is not None:      # stay locked on the same ball while it settles
                d, self.mask = self.det.detect(top, ref=self.mon.anchor, gate=3, ymin=zone_y)
            if d is None:
                d, self.mask = self.det.detect(top, ymin=zone_y)
            if d is None:
                self.mon.reset()
                self.pos = None
                return
            self.pos = d
            self.mon.update(d, t)
            if self.mon.rest_time(t) >= c.rest_secs:
                self.start_px = self.mon.anchor
                self.kf.init(*self.start_px)
                # every other resting ball (past putts, staged balls) is ignored for this putt
                self.parked = [v for v in self.det.valid
                               if hypot(v[0] - self.start_px[0], v[1] - self.start_px[1]) > 2 * c.ball_r_px]
                self.state, self.last_seen = State.ARMED, t
            return

        if self.state == State.ARMED:
            kw = dict(exclude=self.parked, relaxed=True)
            d, self.mask = self.det.detect(top, ref=self.start_px, gate=c.start_move_ft * ppf, **kw)
            if d is not None:                    # ball still on its start spot
                self.pos, self.last_seen = d, t
                return
            d, self.mask = self.det.detect(top, ref=self.start_px, gate=2.5 * ppf, **kw)
            if d is None:
                if t - self.last_seen > c.armed_timeout:
                    self.reset(clear=False)
                return
            self.putt = Putt(t)
            self.putt.add(t - dt, self.start_px)
            self.kf.predict(dt)
            self.pos = self.kf.correct(*d)
            self.putt.add(t, self.pos)
            self.mon.reset()
            self.mon.update(self.pos, t)
            self.lost_since, self.miss = None, 0
            self.state = State.TRACKING
            return

        # TRACKING
        if cup_hit:
            self.finish(t, "holed")
            return
        pred = self.kf.predict(dt)
        gate = min((0.8 * ppf + 3 * self.kf.speed * dt) * (1 + 0.5 * self.miss), 3 * ppf)
        d, self.mask = self.det.detect(top, ref=pred, gate=gate, exclude=self.parked, relaxed=True)
        if d is None:
            self.miss += 1
            self.lost_since = self.lost_since or t
            if t - self.lost_since > c.lost_secs:
                self.finish(t, "lost")
            return
        self.miss, self.lost_since = 0, None
        self.pos = self.kf.correct(*d)
        self.putt.add(t, self.pos)
        self.mon.update(self.pos, t)
        if self.mon.rest_time(t) >= c.stop_secs:
            self.finish(t, "stopped")


# --------------------------------------------------------------------------- rendering
def draw_trail(img, pts, thickness):
    n = len(pts)
    for i in range(1, n):
        f = i / max(n - 1, 1)
        color = (255, int(255 * (1 - f)), int(255 * f))       # cyan -> magenta (BGR)
        cv2.line(img, tuple(int(v) for v in pts[i - 1]), tuple(int(v) for v in pts[i]),
                 color, thickness, cv2.LINE_AA)


def render_canvas(cfg, tr, base=None):
    """Top-down canvas. Black background by default (projector shows only the overlay)."""
    img = np.zeros((cfg.H, cfg.W, 3), np.uint8) if base is None else base.copy()
    cup_r = int(cfg.cup_diam_ft * cfg.px_per_ft / 2)
    cv2.circle(img, tuple(int(v) for v in tr.cup_px), cup_r + 3, (0, 255, 255), 2, cv2.LINE_AA)
    if base is not None:   # dashed-ish start-zone line (debug only)
        zy = int(cfg.H * (1 - cfg.start_zone_frac))
        cv2.line(img, (0, zy), (cfg.W, zy), (255, 200, 0), 1)
    if tr.putt:
        draw_trail(img, tr.putt.xy(), 5)
    if tr.pos is not None and tr.state == State.TRACKING:
        cv2.circle(img, tuple(int(v) for v in tr.pos), int(cfg.ball_r_px) + 4, (0, 165, 255), 2)
    if tr.state == State.SHOWING:
        txt = {"holed": "IN THE HOLE!", "stopped": "MISSED", "lost": "TRACK LOST"}[tr.result]
        cv2.putText(img, txt, (40, cfg.H // 2), cv2.FONT_HERSHEY_SIMPLEX, 2,
                    (0, 255, 255), 5, cv2.LINE_AA)
    return img


# --------------------------------------------------------------------------- debug views
STAGES = {
    "1": "camera + calib", "2": "top-down warp", "3": "raw mask", "4": "cleaned mask",
    "5": "candidates", "6": "tracker overlay", "7": "projector out",
}


def candidates_view(top, det):
    img = top.copy()
    for r in det.dbg.get("recs", []):
        st = r["status"]
        col = (0, 255, 0) if "PICK" in st else (0, 255, 255) if st.startswith("ok") else (0, 0, 255)
        cv2.drawContours(img, [r["cnt"]], -1, col, 2)
        x, y, w, h = cv2.boundingRect(r["cnt"])
        cv2.putText(img, st, (x + w + 3, y + h // 2), cv2.FONT_HERSHEY_SIMPLEX, 0.45, col, 1)
    ref, gate = det.dbg.get("ref"), det.dbg.get("gate")
    if ref is not None:
        cv2.circle(img, (int(ref[0]), int(ref[1])), int(gate), (255, 255, 0), 1)
    return img


def label(img, text):
    img = img if img.ndim == 3 else cv2.cvtColor(img, cv2.COLOR_GRAY2BGR)
    img = img.copy()
    cv2.putText(img, text, (8, 24), cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 255, 0), 2)
    return img


def build_stages(cfg, frame, top, tracker, M, proj_img):
    Minv = np.linalg.inv(M)
    quad = cv2.perspectiveTransform(canvas_corners(cfg).reshape(-1, 1, 2), Minv).astype(np.int32)
    cup = cv2.perspectiveTransform(np.float32([[tracker.cup_px]]), Minv)[0, 0]
    cam = frame.copy()
    cv2.polylines(cam, [quad], True, (0, 255, 255), 2)
    cv2.circle(cam, (int(cup[0]), int(cup[1])), 8, (0, 0, 255), 2)
    d = tracker.det
    blank = np.zeros_like(top)
    ov = render_canvas(cfg, tracker, base=top)
    cv2.putText(ov, tracker.state.name, (10, 50), cv2.FONT_HERSHEY_SIMPLEX, 0.9, (0, 255, 0), 2)
    return {
        "1": cam, "2": top,
        "3": d.dbg.get("raw", blank), "4": d.dbg.get("clean", blank),
        "5": candidates_view(top, d), "6": ov, "7": proj_img,
    }


def grid(stages, h=360):
    tiles = []
    for k in sorted(stages):
        im = label(stages[k], f"{k}: {STAGES[k]}")
        tiles.append(cv2.resize(im, (int(im.shape[1] * h / im.shape[0]), h)))
    w = max(t.shape[1] for t in tiles)
    tiles = [cv2.copyMakeBorder(t, 0, 0, 0, w - t.shape[1], cv2.BORDER_CONSTANT) for t in tiles]
    while len(tiles) % 4:
        tiles.append(np.zeros_like(tiles[0]))
    return np.vstack([np.hstack(tiles[i:i + 4]) for i in range(0, len(tiles), 4)])


def save_snapshots(stages):
    d = Path("debug_snaps") / datetime.now().strftime("%Y%m%d_%H%M%S")
    d.mkdir(parents=True, exist_ok=True)
    for k, im in stages.items():
        cv2.imwrite(str(d / f"{k}_{STAGES[k].replace(' ', '_').replace('+', '')}.png"), im)
    print(f"saved snapshots to {d}")


# --------------------------------------------------------------------------- main
def open_source(s):
    src = int(s) if s.isdigit() else s
    cap = cv2.VideoCapture(src)
    cap.set(cv2.CAP_PROP_BUFFERSIZE, 1)       # keep latency low on live streams
    if not cap.isOpened():
        raise SystemExit(f"cannot open source {s}")
    return cap, (not s.isdigit() and Path(s).exists())


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--source", default="0", help="camera index, stream URL, or video file")
    ap.add_argument("--calibrate", action="store_true")
    ap.add_argument("--calib-proj", action="store_true")
    ap.add_argument("--proj-size", default="1920x1080")
    args = ap.parse_args()

    cfg = Cfg()
    proj_size = tuple(int(v) for v in args.proj_size.split("x"))

    if args.calib_proj:
        calibrate_projector(cfg, proj_size)
        return

    cap, is_file = open_source(args.source)
    if args.calibrate:
        calibrate(cap, cfg)
        return

    M, cup_px = load_calibration(cfg)
    Hp = load_projector_matrix(cfg, proj_size)
    tracker = PuttTracker(cfg, cup_px)
    sensor = CupSensor(cfg.udp_port)
    sensor.start()
    fps = cap.get(cv2.CAP_PROP_FPS) or 30
    n, fs, stage = 0, False, "0"

    cv2.namedWindow("debug")
    cv2.namedWindow("projector", cv2.WINDOW_NORMAL)

    while True:
        ok, frame = cap.read()
        if not ok:
            break
        t = n / fps if is_file else time.monotonic()
        n += 1
        top = cv2.warpPerspective(frame, M, (cfg.W, cfg.H))
        tracker.update(top, t, sensor.poll())

        proj_img = cv2.warpPerspective(render_canvas(cfg, tracker), Hp, proj_size)
        cv2.imshow("projector", proj_img)
        stages = build_stages(cfg, frame, top, tracker, M, proj_img)
        view = grid(stages) if stage == "0" else label(stages[stage], f"{stage}: {STAGES[stage]}")
        cv2.imshow("debug", view)

        k = cv2.waitKey(1) & 0xFF
        if k == ord("q"):
            break
        elif k == ord("c"):
            sensor.trigger()
        elif k == ord("r"):
            tracker.reset()
        elif k in [ord(x) for x in "01234567"]:
            stage = chr(k)
        elif k == ord("p"):
            save_snapshots(stages)
        elif k == ord("f"):
            fs = not fs
            set_fullscreen("projector", fs)

    cap.release()
    cv2.destroyAllWindows()


if __name__ == "__main__":
    main()
