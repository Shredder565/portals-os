"""Sound for Settings and Quick Settings, without wpctl: the same shapes as
settings_pages/sound.py's wpctl helpers, over the PulseAudio protocol, so
they work with the Portals sound service and with PipeWire alike.

    read_state() -> {"sinks": [...], "sources": [...], "out": (0.4, False), "in": (...)}
                    each device {id, name, default, volume, muted}; id is the
                    device's name (stable across restarts)
    set_default(device_id)                 output or input, found by id
    set_volume(target, value)              target SINK or SOURCE, value 0..1
    set_mute(target, muted)
"""
from .pulse import Connection, PulseError

SINK, SOURCE = "@DEFAULT_SINK@", "@DEFAULT_SOURCE@"


def _node(d, default):
    return {"id": d["name"], "name": d["description"], "default": d["name"] == default,
            "volume": round(d["percent"], 2), "muted": d["mute"]}


def read_state():
    try:
        with Connection(name="Portals Settings") as c:
            info = c.server_info()
            sinks = c.sinks()
            sources = [s for s in c.sources() if s.get("monitor_of_sink", 0xFFFFFFFF) == 0xFFFFFFFF]
    except PulseError as e:
        return {"error": f"Couldn't reach the sound service: {e}"}
    st = {"sinks": [_node(s, info["default_sink_name"]) for s in sinks],
          "sources": [_node(s, info["default_source_name"]) for s in sources]}
    for key, nodes in (("out", st["sinks"]), ("in", st["sources"])):
        d = next((n for n in nodes if n["default"]), None)
        st[key] = (d["volume"], d["muted"]) if d else (None, False)
    return st


def set_default(device_id):
    with Connection(name="Portals Settings") as c:
        if any(s["name"] == device_id for s in c.sinks()):
            c.set_default_sink(device_id)
        else:
            c.set_default_source(device_id)


def set_volume(target, value):
    value = max(0.0, min(1.0, value))
    with Connection(name="Portals Settings") as c:
        (c.set_source_volume if target == SOURCE else c.set_sink_volume)(target, value)


def set_mute(target, muted):
    with Connection(name="Portals Settings") as c:
        (c.set_source_mute if target == SOURCE else c.set_sink_mute)(target, bool(muted))
