"""Python side of tcvr.dll, plus the small matrix helpers. Matrices are 4x4
lists of rows; the DLL takes them column by column."""
import ctypes
import math
import os
from ctypes import c_double, c_float, c_int, c_uint, c_wchar_p, POINTER, byref

HERE = os.path.dirname(os.path.abspath(__file__))


class Params(ctypes.Structure):
    _fields_ = [("view", c_float * 32), ("proj", c_float * 32), ("units_per_m", c_float),
                ("world_scale", c_float), ("view_dist", c_float), ("hud_width", c_float),
                ("hud_dist", c_float), ("screen_width", c_float), ("screen_dist", c_float),
                ("screen_y", c_float), ("filter", c_int), ("smooth", c_int),
                ("gun_visible", c_int), ("laser", c_int), ("panel_visible", c_int),
                ("gun", c_float * 16), ("recoil", c_float), ("trigger", c_float),
                ("laser_from", c_float * 3), ("laser_to", c_float * 3), ("laser_hit", c_int),
                ("panel", c_float * 16), ("fade", c_float), ("wide", c_float)]


def load():
    dll = ctypes.CDLL(os.environ.get("TC_VR_DLL") or os.path.join(HERE, "tcvr.dll"))
    dll.tcvr_error.restype = dll.tcvr_why.restype = ctypes.c_char_p
    dll.tcvr_eye.restype = c_uint
    dll.tcvr_init.argtypes = [c_int, c_int, ctypes.c_char_p]
    dll.tcvr_update.argtypes = dll.tcvr_render.argtypes = [POINTER(Params)]
    dll.tcvr_aim.argtypes = [c_float * 3, c_float * 3, c_float * 5]
    dll.tcvr_feed.argtypes = [c_int, c_int, c_int, c_float, c_float, c_int, c_uint]
    dll.tcvr_panel.argtypes = [c_wchar_p, c_wchar_p, c_int, c_wchar_p]
    dll.tcvr_stats.argtypes = [c_double * 8]
    dll.tcvr_muzzle.argtypes = [c_float * 3]
    dll.tcvr_state_ask.argtypes = [c_int, c_int]
    dll.tcvr_continues.argtypes, dll.tcvr_continues.restype = [c_int], None
    dll.tcvr_state.argtypes = [ctypes.c_longlong * 3]
    dll.tcvr_state_ask.restype = dll.tcvr_feed.restype = dll.tcvr_panel.restype = dll.tcvr_stats.restype = None
    return dll


def columns(m):
    return [m[r][c] for c in range(4) for r in range(4)]


def mul(a, b):
    return [[sum(a[r][k] * b[k][c] for k in range(4)) for c in range(4)] for r in range(4)]


def point(m, p):
    return [m[r][0] * p[0] + m[r][1] * p[1] + m[r][2] * p[2] + m[r][3] for r in range(3)]


def turn(m, d):
    return [m[r][0] * d[0] + m[r][1] * d[1] + m[r][2] * d[2] for r in range(3)]


def inverse(m):
    """Of a rotation plus a move."""
    rot = [[m[c][r] for c in range(3)] for r in range(3)]
    return [rot[r] + [-sum(rot[r][k] * m[k][3] for k in range(3))] for r in range(3)] + [[0, 0, 0, 1]]


def move(x, y, z):
    return [[1, 0, 0, x], [0, 1, 0, y], [0, 0, 1, z], [0, 0, 0, 1]]


def pitch(degrees):
    c, s = math.cos(math.radians(degrees)), math.sin(math.radians(degrees))
    return [[1, 0, 0, 0], [0, c, -s, 0], [0, s, c, 0], [0, 0, 0, 1]]


def yaw(radians):
    c, s = math.cos(radians), math.sin(radians)
    return [[c, 0, s, 0], [0, 1, 0, 0], [-s, 0, c, 0], [0, 0, 0, 1]]


def heading(m):
    """The upright frame a pose faces: its place, turned only about the vertical."""
    w = mul(move(m[0][3], m[1][3], m[2][3]), yaw(math.atan2(m[0][2], m[2][2])))
    return w


def projection(left, right, top, bottom, near=0.05):
    """From SteamVR's four half-angle tangents (top is negative), nothing cut off far away."""
    a, b = 1 / (right - left), 1 / (bottom - top)
    return [[2 * a, 0, (right + left) * a, 0], [0, 2 * b, (bottom + top) * b, 0],
            [0, 0, -1, -2 * near], [0, 0, -1, 0]]
