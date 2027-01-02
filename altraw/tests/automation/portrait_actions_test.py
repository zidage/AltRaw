#  Copyright 2027 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0

"""Check the installed action decisions where the editor refuses invalid input."""

import json
from pathlib import Path
import runpy
import unittest


PACKAGE = Path(__file__).resolve().parents[3] / "plugins" / "org.altraw.portrait"
RUN = runpy.run_path(PACKAGE / "main.py")["run"]


class ActionInput:
    host_mode = "headless"

    def __init__(self, edges=1):
        self.calls = []
        self.edges = edges
        self.models = {"available": True, "model_set_version": 2}

    def tr(self, key):
        return key

    def call(self, method, **params):
        self.calls.append((method, params))
        if method == "nodes.graph":
            return {"nodes": [{"node_id": "display", "type": "alcedo.node.drt"}],
                    "edges": [{"to_node": "display", "to_port": "image", "from_node": str(i)}
                              for i in range(self.edges)]}
        if method == "masks.capabilities":
            return self.models
        if method == "nodes.insert":
            return {"node_id": "added"}
        if method == "masks.add_ai":
            raise RuntimeError("class absent")
        if method == "masks.add":
            return {"mask_id": "mask"}
        if method not in ("nodes.rename", "editor.skin_retouch_preset"):
            raise AssertionError(method)


class PortraitActions(unittest.TestCase):
    def test_missing_or_ambiguous_display_input_stops_before_any_edit(self):
        for count in (0, 2):
            ctx = ActionInput(count)
            with self.assertRaisesRegex(ValueError, "edge"):
                RUN(ctx, "soft", {"area": "skin"})
            self.assertEqual(ctx.calls, [("nodes.graph", {})])

    def test_unavailable_or_older_models_leave_the_graph_unchanged(self):
        for ready, version in ((False, 2), (True, 1)):
            ctx = ActionInput()
            ctx.models = {"available": ready, "model_set_version": version}
            with self.assertRaisesRegex(RuntimeError, "models"):
                RUN(ctx, "natural", {"area": "skin"})
            self.assertEqual(ctx.calls, [("nodes.graph", {}), ("masks.capabilities", {"kind": "ai"})])

    def test_missing_skin_never_applies_a_grade_field(self):
        for command in ("natural", "soft", "even_tone", "brighten", "rosy"):
            for area in ("skin", "face_skin", "body_skin"):
                ctx = ActionInput()
                with self.assertRaisesRegex(RuntimeError, "class absent"):
                    RUN(ctx, command, {"area": area})
                self.assertEqual(ctx.calls[-1], ("masks.add_ai", {
                    "node_id": "added", "tasks": [{"task": area}]}))
                self.assertFalse(any(m.startswith("editor.") for m, _ in ctx.calls))

    def test_manual_smoothing_needs_no_inference_or_headless_tool_selection(self):
        ctx = ActionInput()
        self.assertEqual(RUN(ctx, "local_smooth", {"area": "body_skin"}),
                         {"node_ids": ["added"], "mask_ids": ["mask"]})
        self.assertEqual(ctx.calls[-2:], [
            ("masks.add", {"node_id": "added", "kind": "brush", "empty": True}),
            ("editor.skin_retouch_preset", {"node_id": "added", "preset": "Soft"})])

    def test_both_catalogs_cover_the_actual_panel_and_commands(self):
        def load(name):
            return json.loads((PACKAGE / name).read_text(encoding="utf-8"))

        manifest = load("manifest.json")
        controls = load("tools.json")["controls"]
        strings = load(manifest["translations"])
        self.assertEqual(set(strings), {"en", "zh-CN"})
        fields = [ctrl for item in controls for ctrl in item.get("controls", [item])]
        commands = {ctrl["command"] for ctrl in fields if ctrl["type"] == "button"}
        self.assertEqual(commands, {c["id"] for c in manifest["commands"]})
        self.assertEqual(len(commands), 7)
        for command in manifest["commands"]:
            self.assertEqual(command["parameters"], [controls[1]])
        for catalog in strings.values():
            keys = [manifest["name"], manifest["description"], *controls[1]["choices"]]
            keys.extend(c["label"] for c in fields + manifest["contributes"])
            for key in keys:
                self.assertTrue(catalog[key].strip())


if __name__ == "__main__":
    unittest.main()
