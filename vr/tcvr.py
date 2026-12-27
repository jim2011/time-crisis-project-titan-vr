"""Time Crisis: Project Titan in VR, through SteamVR.

Stand inside the game: the world is drawn for each eye from where your head is,
with a pistol in your hand. "Play Time Crisis VR.cmd" in the folder above starts
the game and this together. See README.md here for the controls.

Needs: py -m pip install openvr
"""
import ctypes
import faulthandler
import json
import math
import os
import sys
import time
import traceback

from tcvr_lib import (HERE, Params, byref, columns, heading, inverse, load, move, mul,
                      pitch, point, projection, turn)

LOG = open(os.path.join(HERE, "tcvr_log.txt"), "w", buffering=1, encoding="utf-8")
faulthandler.enable(LOG)
SETTINGS = os.path.join(HERE, "tcvr_settings.json")
F3 = ctypes.c_float * 3

UNITS_PER_M = 220.0          # game units in a metre: a guard is then about 1.7 m tall
DUCK_IN, DUCK_OUT = 0.20, 0.12   # metres below standing height to enter and leave cover
CLEAR = [[1, 0, 0, 0], [0, 1, 0, 0], [0, 0, 1, 0], [0, 0, 0, 1]]


def log(message):
    line = time.strftime("%H:%M:%S ") + message
    if sys.stdout:
        print(line, flush=True)
    LOG.write(line + "\n")


# ---- options ------------------------------------------------------------------

class Option:
    def __init__(self, key, name, default, low=None, high=None, step=None, unit="",
                 names=None, scale=1):
        self.key, self.name, self.default = key, name, default
        self.low, self.high, self.step, self.unit = low, high, step, unit
        self.names, self.scale = names, scale

    def text(self, value):
        if self.names:
            return self.names[value]
        return f"{value * self.scale:g}{self.unit}"

    def change(self, value, way):
        if self.names:
            return (value + way) % len(self.names)
        return min(max(value + way * self.step, self.low), self.high)

    def valid(self, value):
        if isinstance(value, bool) or not isinstance(value, (int, float)):
            return False
        if self.names:
            return isinstance(value, int) and 0 <= value < len(self.names)
        return math.isfinite(value) and self.low <= value <= self.high


OFF_ON = ("Off", "On")
OPTIONS = [
    Option("hand", "Starting hand", 0, names=("Right", "Left")),
    Option("cover", "Cover", 0, names=("Hold a button", "Really duck")),
    Option("laser", "Laser", 1, names=OFF_ON),
    Option("angle", "Gun angle", 0, -60, 60, 1, "\u00b0"),
    Option("vibration", "Vibration", 1, names=OFF_ON),
    Option("size", "World size", 100, 25, 400, 5, "%"),
    Option("distance", "Extra distance", 40, 0, 100, 5, " cm"),
    Option("hud", "Score and ammo size", 100, 50, 200, 10, "%"),
    Option("screen", "Menu screen size", 100, 50, 200, 10, "%"),
    Option("filter", "Textures", 1, names=("Sharp pixels", "Smooth")),
    Option("smooth", "Motion", 1, names=("Original 30", "Smooth")),
    Option("quality", "Picture sharpness", 100, 50, 150, 10, "%"),
    Option("continues", "Unlimited continues", 1, names=OFF_ON),
    Option("slot", "Save slot", 0, names=("1", "2", "3")),
]
SAVE, LOAD = "Save game", "Load game"
DO = [SAVE, LOAD, "Recentre", "Reset all options", "Back to the game"]


class Settings(dict):
    def __init__(self):
        super().__init__({o.key: o.default for o in OPTIONS})
        try:
            with open(SETTINGS, encoding="utf-8") as f:
                saved = json.load(f)
            for o in OPTIONS:
                if o.valid(saved.get(o.key)):
                    self[o.key] = saved[o.key]
        except (OSError, ValueError, AttributeError):
            pass

    def save(self):
        spare = SETTINGS + ".new"
        with open(spare, "w", encoding="utf-8") as f:
            json.dump(self, f, indent=2)
        os.replace(spare, SETTINGS)


class Menu:
    """The options panel. It holds the game paused while it is up."""

    def __init__(self, settings):
        self.settings, self.open, self.row, self.pose = settings, False, 0, CLEAR
        self.repeat, self.held, self.drawn = 0.0, None, None
        self.times, self.note, self.sure = [0, 0, 0], "", None

    def toggle(self, head):
        self.open = not self.open
        if self.open:
            self.pose = mul(heading(head), move(0, -0.1, -1.3))
            self.held, self.drawn = "wait", None     # ignore a stick already pushed
            self.note, self.sure = "", None
        else:
            self.settings.save()

    def stick(self, x, y, now):
        """Turn a held thumbstick into steps; returns (rows down, change)."""
        push = None
        if max(abs(x), abs(y)) > 0.6:
            push = ("x", 1 if x > 0 else -1) if abs(x) > abs(y) else ("y", -1 if y > 0 else 1)
        if push is None:
            self.held = None
            return 0, 0
        if self.held == "wait":
            return 0, 0
        if push != self.held:
            self.held, self.repeat = push, now + 0.4
        elif now < self.repeat:
            return 0, 0
        else:
            self.repeat = now + 0.09
        return (push[1], 0) if push[0] == "y" else (0, push[1])

    def step(self, down, change, press, reset):
        """Returns the name of an action row that was chosen, if any."""
        rows = len(OPTIONS) + len(DO)
        if down or change:
            self.note, self.sure = "", None
        self.row = (self.row + down) % rows
        if self.row >= len(OPTIONS):
            return DO[self.row - len(OPTIONS)] if press else None
        o = OPTIONS[self.row]
        if reset:
            self.settings[o.key] = o.default
        elif change or press:
            self.settings[o.key] = o.change(self.settings[o.key], change or (1 if o.names else 0))
        return None

    def when(self):
        """When the chosen slot was saved."""
        at = self.times[self.settings["slot"]]
        if not at:
            return "empty"
        t = time.localtime(at)
        return time.strftime("%b ", t) + f"{t.tm_mday}, {t.tm_hour % 12 or 12}:" + time.strftime("%M %p", t)

    def draw(self, dll):
        state = (self.row, tuple(self.settings.values()), tuple(self.times), self.note)
        if state == self.drawn:
            return
        self.drawn = state
        rows = [f"{o.name}\t{o.text(self.settings[o.key])}" for o in OPTIONS]
        rows[-1] += ": " + self.when()
        rows += [d + "\t" + (self.note if i + len(OPTIONS) == self.row else "") for i, d in enumerate(DO)]
        dll.tcvr_panel("Options", "\n".join(rows) + "\n", self.row,
                       "Stick: choose and change    Trigger or A: select    Stick click: default")


# ---- SteamVR ------------------------------------------------------------------

BUTTONS = {"leave_cover": "boolean", "recentre": "boolean", "laser": "boolean", "menu": "boolean",
           "stick_click": "boolean", "gun_b": "boolean", "trigger": "vector1", "grip": "vector1",
           "stick": "vector2", "aim": "pose", "buzz": "vibration"}


def bindings(kind, right, left):
    """right/left: {button path: action}. Triggers, grips and sticks are the same on both."""
    sources, poses, haptics = [], [], []
    for hand, extra in (("right", right), ("left", left)):
        base = f"/user/hand/{hand}"

        def add(part, mode, **inputs):
            sources.append({"path": f"{base}/input/{part}", "mode": mode, "inputs": {
                k: {"output": f"/actions/tc/in/{v}"} for k, v in inputs.items()}})
        add("trigger", "trigger", pull="trigger")
        add("grip", "trigger", pull="grip")
        add("thumbstick", "joystick", position="stick", click="stick_click")
        for part, action in extra.items():
            add(part, "button", click=action)
        poses.append({"output": "/actions/tc/in/aim", "path": f"{base}/pose/openxr_aim"})
        haptics.append({"output": "/actions/tc/out/buzz", "path": f"{base}/output/haptic"})
    return {"controller_type": kind, "name": "Time Crisis: Project Titan VR", "bindings": {
        "/actions/tc": {"sources": sources, "poses": poses, "haptics": haptics}}}


def write_actions():
    frame = bindings("frame_controller",
                     {"a": "leave_cover", "b": "laser", "x": "gun_b", "y": "recentre", "menu": "menu"},
                     {"dpad_down": "leave_cover", "dpad_right": "laser", "dpad_left": "gun_b",
                      "dpad_up": "recentre", "view": "menu"})
    actions = [{"name": f"/actions/tc/{'out' if kind == 'vibration' else 'in'}/{name}", "type": kind}
               for name, kind in BUTTONS.items()]
    manifest = {"default_bindings": [{"controller_type": "frame_controller",
                                      "binding_url": "tcvr_bindings_frame.json"}],
                "action_sets": [{"name": "/actions/tc", "usage": "leftright"}],
                "actions": actions}
    for name, data in (("tcvr_actions.json", manifest), ("tcvr_bindings_frame.json", frame)):
        with open(os.path.join(HERE, name), "w", encoding="utf-8") as f:
            json.dump(data, f, indent=2)
    return os.path.join(HERE, "tcvr_actions.json")


def rows34(m):
    return [[m.m[r][c] for c in range(4)] for r in range(3)] + [[0, 0, 0, 1]]


class Hand:
    def __init__(self, source):
        self.source = source
        self.pose, self.trigger, self.grip, self.stick = None, 0.0, 0.0, (0.0, 0.0)
        self.down, self.pressed, self.firing, self.gripping = {}, {}, False, False


class Headset:
    def __init__(self):
        import openvr
        self.vr = openvr
        self.system = openvr.init(openvr.VRApplication_Scene)
        self.compositor = openvr.VRCompositor()
        self.compositor.setTrackingSpace(openvr.TrackingUniverseStanding)
        self.input = openvr.VRInput()
        self.input.setActionManifestPath(write_actions())
        self.handles = {n: self.input.getActionHandle(
            f"/actions/tc/{'out' if k == 'vibration' else 'in'}/{n}") for n, k in BUTTONS.items()}
        self.sets = (openvr.VRActiveActionSet_t * 1)()
        self.sets[0].ulActionSet = self.input.getActionSetHandle("/actions/tc")
        self.hands = [Hand(self.input.getInputSourceHandle(f"/user/hand/{h}")) for h in ("right", "left")]
        self.poses = (openvr.TrackedDevicePose_t * openvr.k_unMaxTrackedDeviceCount)()
        self.bounds = openvr.VRTextureBounds_t(0, 0, 1, 1)
        self.event = openvr.VREvent_t()
        self.trouble = None
        self.eyes()

    def eyes(self):
        self.projections = [projection(*self.system.getProjectionRaw(e)) for e in (0, 1)]
        self.eye_to_head = [rows34(self.system.getEyeToHeadTransform(e)) for e in (0, 1)]

    def size(self):
        return self.system.getRecommendedRenderTargetSize()

    def wait(self):
        """Wait for the next frame; returns the head's pose or None."""
        try:
            self.compositor.waitGetPoses(self.poses, None)
            self.trouble = None
        except Exception as error:          # another program has the headset for now
            self.note(error)
        head = self.poses[self.vr.k_unTrackedDeviceIndex_Hmd]
        return rows34(head.mDeviceToAbsoluteTracking) if head.bPoseIsValid else None

    def note(self, error):
        if type(error).__name__ != self.trouble:
            self.trouble = type(error).__name__
            log(f"SteamVR: {self.trouble}")

    def events(self):
        """Returns True when SteamVR asks the program to end."""
        while self.system.pollNextEvent(self.event):
            kind = self.event.eventType
            if kind == self.vr.VREvent_Quit:
                self.system.acknowledgeQuit_Exiting()
                return True
            if kind == self.vr.VREvent_IpdChanged:
                self.eyes()
        return False

    def read(self):
        self.input.updateActionState(self.sets)
        for hand in self.hands:
            def value(name):
                return self.input.getAnalogActionData(self.handles[name], hand.source)
            hand.trigger, hand.grip = value("trigger").x, value("grip").x
            stick = value("stick")
            hand.stick = (stick.x, stick.y)
            hand.pressed = {}
            for name, kind in BUTTONS.items():
                if kind == "boolean":
                    now = bool(self.input.getDigitalActionData(self.handles[name], hand.source).bState)
                    hand.pressed[name] = now and not hand.down.get(name, True)
                    hand.down[name] = now
            pose = self.input.getPoseActionDataForNextFrame(
                self.handles["aim"], self.vr.TrackingUniverseStanding, hand.source)
            hand.pose = (rows34(pose.pose.mDeviceToAbsoluteTracking)
                         if pose.bActive and pose.pose.bPoseIsValid else None)

    def buzz(self, hand, seconds, strength):
        try:
            self.input.triggerHapticVibrationAction(self.handles["buzz"], 0, seconds, 160, strength, hand.source)
        except Exception as error:
            self.note(error)

    def submit(self, dll):
        try:
            for eye in (0, 1):
                texture = self.vr.Texture_t()
                texture.handle = dll.tcvr_eye(eye)
                texture.eType = self.vr.TextureType_OpenGL
                texture.eColorSpace = self.vr.ColorSpace_Gamma
                self.compositor.submit(eye, texture, self.bounds)
        except Exception as error:
            self.note(error)
        dll.tcvr_flush()


# ---- the game loop --------------------------------------------------------------

def recoil(age):
    """0..1 after a shot: a quick kick up, then back by 0.15 s."""
    if age < 0 or age >= 0.15:
        return 0.0
    if age < 0.018:
        return math.sin(age / 0.018 * math.pi / 2)
    t = (age - 0.018) / 0.132
    return 1 - t * t * (3 - 2 * t)


class Player:
    """Everything between the headset and the game, one headset frame at a time."""

    def __init__(self, dll, headset, settings):
        self.dll, self.headset, self.settings = dll, headset, settings
        self.menu, self.params = Menu(settings), Params()
        self.base, self.gun_hand = None, settings["hand"]
        self.shots, self.shot_time, self.ducked, self.mode = 0, -1.0, False, 0
        self.a_used = False
        self.held, self.aim, self.paused = 0, (-1.0, -1.0), False
        self.quality, self.hand_was = None, settings["hand"]
        self.doing, self.give_up = None, 0.0        # a save or load the game is busy with

    def recentre(self, head):
        self.base, self.ducked = heading(head), False
        log("Recentred")

    def resize(self):
        if self.quality != self.settings["quality"]:
            self.quality = self.settings["quality"]
            w, h = (max(int(n * self.quality / 100) // 2 * 2, 64) for n in self.headset.size())
            if not self.dll.tcvr_size(w, h):
                raise RuntimeError("eye pictures: " + self.dll.tcvr_error().decode())
            log(f"Drawing {w} x {h} for each eye")

    def save_or_load(self, what, now):
        menu, slot = self.menu, self.settings["slot"]
        if self.doing:
            return
        filled = menu.times[slot] != 0
        if what == LOAD and not filled:
            menu.note = "This slot is empty"
        elif self.mode == 0:
            menu.note = "Wait for the game to start"
        elif filled and menu.sure != (what, slot) and (what == SAVE or self.mode == 1):
            menu.sure = (what, slot)
            menu.note = "Again to replace it" if what == SAVE else "Again to leave this game"
        else:
            menu.sure, menu.note = None, "Saving" if what == SAVE else "Loading"
            self.doing, self.give_up = what, now + 8
            self.dll.tcvr_state_ask(slot, int(what == LOAD))

    def follow_state(self, now):
        """The game has to run for a moment to save or load; then it is held again."""
        times = (ctypes.c_longlong * 3)()
        state = self.dll.tcvr_state(times)
        self.menu.times = list(times)
        if not self.doing or (state == 0 and now < self.give_up):
            return
        what, self.doing = self.doing, None
        log(f"{what}, slot {self.settings['slot'] + 1}: " + ("done" if state == 1 else "did not work"))
        if state != 1:
            self.menu.note = "That did not work"
        elif what == SAVE:
            self.menu.note = "Saved"
        elif self.menu.open:
            self.menu.toggle(CLEAR)

    def buttons(self, head, now):
        """Read the controllers. Returns True while leaving cover."""
        s, hands = self.settings, self.headset.hands
        if s["hand"] != self.hand_was:                    # changed in the options
            self.gun_hand = self.hand_was = s["hand"]
        if any(h.pressed["menu"] for h in hands):
            self.menu.toggle(mul(inverse(self.base), head))
        if any(h.pressed["recentre"] for h in hands):
            self.recentre(head)
        # In the options a stick click restores the chosen line instead.
        if any(h.pressed["laser"] for h in hands) or (hands[0].pressed["stick_click"] and not self.menu.open):
            s["laser"] ^= 1
            s.save()
        shot = False
        for i, h in enumerate(hands):
            was = h.firing
            h.firing = h.trigger > (0.35 if was else 0.55)
            h.gripping = h.grip > (0.3 if h.gripping else 0.5)
            if h.firing and not was and h.pose:
                if self.menu.open or self.gun_hand == i or not hands[self.gun_hand].firing:
                    self.gun_hand, shot = i, True
        # A selects in the options, and only leaves cover again after it was let go.
        select = self.menu.open and hands[0].pressed["leave_cover"]
        self.a_used = hands[0].down["leave_cover"] and (self.a_used or self.menu.open)
        if self.menu.open:
            self.held = 0
            stick = max((h.stick for h in hands), key=lambda v: max(abs(v[0]), abs(v[1])))
            down, change = self.menu.stick(*stick, now)
            did = self.menu.step(down, change, shot or select, any(h.pressed["stick_click"] for h in hands))
            if did == "Recentre":
                self.recentre(head)
                self.menu.toggle(mul(inverse(self.base), head))
            elif did in (SAVE, LOAD):
                self.save_or_load(did, now)
            elif did == "Reset all options":
                s.update({o.key: o.default for o in OPTIONS if o.key != "slot"})
                self.gun_hand = self.hand_was = s["hand"]
            elif did:
                self.menu.toggle(CLEAR)
            return
        out = any(h.gripping or (h.down["leave_cover"] and not (i == 0 and self.a_used))
                  for i, h in enumerate(hands))
        if s["cover"] == 1 and self.mode == 1:
            drop = self.base[1][3] - head[1][3]
            self.ducked = drop > (DUCK_OUT if self.ducked else DUCK_IN)
            out = out or not self.ducked
        gun = hands[self.gun_hand]
        if shot:
            self.shots += 1
            self.shot_time = now
            if s["vibration"]:
                self.headset.buzz(gun, 0.06, 0.9)
        self.held = (1 if gun.firing else 0) | (2 if out else 0) | (4 if any(
            h.down["gun_b"] for h in hands) else 0)

    def frame(self, head, now):
        """One headset frame, up to the finished pictures."""
        s, p, dll = self.settings, self.params, self.dll
        lost = head is None
        if not lost:
            if self.base is None:
                self.recentre(head)
            self.buttons(head, now)
        self.resize()
        self.follow_state(now)
        self.paused = not self.doing and (
            lost or self.menu.open or bool(self.headset.system.shouldApplicationPause()))
        if lost:
            self.held, self.aim, self.ducked = 0, (-1.0, -1.0), False
            self.feed()
            return False
        room = inverse(self.base)
        for eye in (0, 1):
            view = inverse(mul(room, mul(head, self.headset.eye_to_head[eye])))
            p.view[16 * eye:16 * eye + 16] = columns(view)
            p.proj[16 * eye:16 * eye + 16] = columns(self.headset.projections[eye])
        p.units_per_m, p.world_scale, p.view_dist = UNITS_PER_M, s["size"] / 100, s["distance"] / 100
        p.hud_width, p.hud_dist = 1.8 * s["hud"] / 100, 2.5
        p.screen_width, p.screen_dist, p.screen_y = 2.4 * s["screen"] / 100, 2.2, 0.0
        p.filter, p.smooth, p.wide, p.fade = s["filter"], s["smooth"], 3.0, 0.0
        self.mode = dll.tcvr_update(byref(p))
        p.panel_visible = int(self.menu.open or self.mode == 0)
        if self.menu.open:
            self.menu.draw(dll)
            p.panel[:] = columns(self.menu.pose)
        elif self.mode == 0 and self.menu.drawn != "sign":
            self.menu.drawn = "sign"
            dll.tcvr_panel("The game is starting", "This takes a few seconds.\n", -1,
                           "Face forward and press Y to recentre.")
            p.panel[:] = columns(move(0, 0, -1.6))

        pose = self.headset.hands[self.gun_hand].pose
        p.gun_visible, p.laser, self.aim = int(pose is not None and not self.menu.open), 0, (-1.0, -1.0)
        if pose:
            gun = mul(mul(room, pose), pitch(s["angle"]))
            p.gun[:] = columns(gun)
            p.recoil, p.trigger = recoil(now - self.shot_time), self.headset.hands[self.gun_hand].trigger
            muzzle, out = F3(), (ctypes.c_float * 5)()
            dll.tcvr_muzzle(muzzle)
            start, way = point(gun, muzzle), turn(gun, (0, 0, -1))
            hit = dll.tcvr_aim(F3(*start), F3(*way), out)
            if hit:
                self.aim = (out[0], out[1])
            if s["laser"] and not self.menu.open:
                p.laser, p.laser_hit = 1, int(hit == 1)
                p.laser_from[:], p.laser_to[:] = start, out[2:5]
        self.feed()
        error = dll.tcvr_render(byref(p))
        if error:
            raise RuntimeError(f"drawing failed ({error:#x})")
        return True

    def feed(self):
        self.dll.tcvr_continues(self.settings["continues"])
        self.dll.tcvr_feed(1, int(self.paused), 1, self.aim[0], self.aim[1], self.held, self.shots)


def run(still_going=lambda: True):
    """Runs until the game or SteamVR ends."""
    settings = Settings()
    dll = load()
    if not dll.tcvr_open():
        raise RuntimeError("could not share the scene with the game: " + dll.tcvr_error().decode())
    log("Connecting to SteamVR")
    headset = Headset()
    try:
        w, h = headset.size()
        if not dll.tcvr_init(w, h, os.path.join(HERE, "models", "namco-gun.tcgun").encode("mbcs")):
            raise RuntimeError("could not start drawing: " + dll.tcvr_error().decode())
        player = Player(dll, headset, settings)
        log("Running")
        frames, late, since, mode, stats = 0, [], time.perf_counter(), None, (ctypes.c_double * 8)()
        dll.tcvr_stats(stats)
        scenes = stats[3]
        while still_going():
            head = headset.wait()
            if headset.events():
                log("SteamVR asked to stop")
                break
            start = time.perf_counter()
            headset.read()
            if player.frame(head, start):
                headset.submit(dll)
                frames += 1
            else:
                time.sleep(0.01)
            now = time.perf_counter()
            late.append(now - start)
            if player.mode != mode:
                mode = player.mode
                log("Showing " + ("nothing yet", "the game world", "a flat game screen", "a movie")[mode])
            if now - since >= 10:
                dll.tcvr_stats(stats)
                late.sort()
                log(f"{frames / (now - since):.0f} headset pictures and {(stats[3] - scenes) / (now - since):.0f} "
                    f"game pictures a second, work {late[len(late) // 2] * 1e3:.1f} ms, "
                    f"slowest 1% {late[len(late) * 99 // 100] * 1e3:.1f} ms")
                frames, late, since, scenes = 0, [], now, stats[3]
        settings.save()
    finally:
        dll.tcvr_feed(0, 0, 0, -1, -1, 0, 0)
        headset.vr.shutdown()
        dll.tcvr_close()
        log("Stopped")


if __name__ == "__main__":
    try:
        run()
    except KeyboardInterrupt:
        log("Stopped with Ctrl+C")
    except BaseException:
        log(traceback.format_exc())
        raise SystemExit(1)
