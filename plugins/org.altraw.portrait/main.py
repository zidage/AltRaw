#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Build editable portrait grades with the same commands as an external client."""


def _edge(ctx):
    graph = ctx.call("nodes.graph")
    displays = [n["node_id"] for n in graph["nodes"] if n["type"] == "alcedo.node.drt"]
    edges = [e for e in graph["edges"] if e["to_node"] in displays and e["to_port"] == "image"]
    if len(displays) != 1 or len(edges) != 1:
        raise ValueError(ctx.tr("edge"))
    return edges[0]


def _insert(ctx, edge, name, action="serial"):
    grade = ctx.call("nodes.insert", action=action, edge=edge)["node_id"]
    ctx.call("nodes.rename", node_id=grade, name=ctx.tr(name))
    return grade


def _brush(ctx, edge, pair):
    grades = [_insert(ctx, edge, "dodge" if pair else "local_smooth")]
    if pair:
        grades.append(_insert(ctx, _edge(ctx), "burn", "parallel"))
    masks = [ctx.call("masks.add", node_id=g, kind="brush", empty=True)["mask_id"]
             for g in grades]
    if pair:
        for grade, ev in zip(grades, (0.5, -0.5)):
            ctx.call("editor.set", node_id=grade, field="exposure", value=ev)
    else:
        ctx.call("editor.skin_retouch_preset", node_id=grades[0], preset="Soft")
    if ctx.host_mode == "gui":
        ctx.call("masks.select_brush", node_id=grades[0], mask_id=masks[0],
                 hardness=0, flow=5 if pair else 20)
    return {"node_ids": grades, "mask_ids": masks}


def run(ctx, command, params):
    edge = _edge(ctx)
    manual = command in ("local_smooth", "dodge_burn")
    if manual:
        if not ctx.call("masks.capabilities", kind="brush")["available"]:
            raise RuntimeError(ctx.tr("brush"))
        return _brush(ctx, edge, command == "dodge_burn")

    models = ctx.call("masks.capabilities", kind="ai")
    if not models["available"] or models["model_set_version"] < 2:
        raise RuntimeError(ctx.tr("models"))
    grade = _insert(ctx, edge, command)
    mask = ctx.call("masks.add_ai", node_id=grade, tasks=[{"task": params["area"]}])
    presets = {"natural": "Natural", "soft": "Soft", "even_tone": "Even Skin Tone"}
    if command in presets:
        ctx.call("editor.skin_retouch_preset", node_id=grade, preset=presets[command])
    else:
        field, value = {"brighten": ("brightness", 15), "rosy": ("rosiness", 12)}[command]
        ctx.call("editor.set", node_id=grade, field="grade_skin_retouch_" + field, value=value)
    return {"node_ids": [grade], "mask_ids": [mask["mask_id"]]}
