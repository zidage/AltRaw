#  Copyright 2026 Yurun Zi
#  SPDX-License-Identifier: Apache-2.0
"""Build and check the AI Mask portrait model. See selfie_multiclass.md for the tool versions."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import zipfile

import numpy as np


SOURCE_SHA256 = "c6748b1253a99067ef71f7e26ca71096cd449baefa8f101900ea23016507e0e0"
LABELS = ["background", "hair", "body-skin", "face-skin", "clothes", "others"]
IMAGE = (1, 256, 256, 3)
LOGITS = (1, 256, 256, 6)
MAX_ERROR = 0.0001


def check_digest(path: Path, expected: str):
    """Check input bytes before any parser or interpreter loads the model."""
    with path.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    if digest != expected:
        raise ValueError(f"Unexpected SHA-256 for {path}: {digest}")


def reference_model(source: Path):
    """Check the source before loading it. Read logits directly from the Lite interpreter."""
    check_digest(source, SOURCE_SHA256)
    with zipfile.ZipFile(source) as archive:
        if archive.read("labels.txt").decode().splitlines() != LABELS:
            raise ValueError("Unexpected class order")
    if os.name == "nt":
        from tensorflow import lite
        Interpreter = lite.Interpreter
    else:
        from ai_edge_litert.interpreter import Interpreter

    model = Interpreter(model_path=str(source), num_threads=1)
    model.allocate_tensors()
    [image] = model.get_input_details()
    [scores] = model.get_output_details()
    for tensor, name, shape in [(image, "input_29", IMAGE), (scores, "Identity", LOGITS)]:
        if (tensor["name"] != name or tuple(tensor["shape"]) != shape or
                tensor["dtype"] != np.float32):
            raise ValueError(f"Unexpected Lite tensor for {name}")

    def infer(value):
        model.set_tensor(image["index"], value)
        model.invoke()
        return model.get_tensor(scores["index"])

    return infer


def order_constants(graph):
    """Replace tf2onnx's variable constant names and order with their first use in the graph."""
    constants = {item.name: item for item in graph.initializer}
    names = {}
    for node in graph.node:
        for index, name in enumerate(node.input):
            if name in constants:
                node.input[index] = names.setdefault(name, f"constant_{len(names)}")
    del graph.initializer[:]
    for name, stable_name in names.items():
        constants[name].name = stable_name
        graph.initializer.append(constants[name])


def export_onnx(source: Path, target: Path):
    """Export the fixed NHWC graph and check its physical input and output with ONNX Runtime."""
    import onnx
    import onnxruntime as ort
    import tf2onnx

    model, _ = tf2onnx.convert.from_tflite(str(source), opset=17)
    model.graph.doc_string = ""  # tf2onnx writes the local source path here.
    model.graph.name = "selfie_multiclass"
    order_constants(model.graph)
    onnx.checker.check_model(model, full_check=True)
    onnx.save(model, target)
    session = ort.InferenceSession(str(target), providers=["CPUExecutionProvider"])
    [image] = session.get_inputs()
    [scores] = session.get_outputs()
    for tensor, name, shape in [(image, "input_29", IMAGE), (scores, "Identity", LOGITS)]:
        if tensor.name != name or tuple(tensor.shape) != shape or tensor.type != "tensor(float)":
            raise ValueError(f"Unexpected ONNX tensor for {name}")
    return lambda value: session.run(["Identity"], {"input_29": value})[0]


def export_coreml(onnx: Path, target: Path):
    """Trace the checked ONNX graph, compile it, then load the actual compiled directory."""
    import coremltools as ct
    import onnx2torch
    import torch

    with torch.no_grad():
        traced = torch.jit.trace(onnx2torch.convert(str(onnx)).eval(), torch.zeros(IMAGE))
    model = ct.convert(traced, inputs=[ct.TensorType(name="image", shape=IMAGE)],
                       outputs=[ct.TensorType(name="logits")], compute_precision=ct.precision.FLOAT32,
                       minimum_deployment_target=ct.target.macOS13, skip_model_load=True)
    # The compiler serializes this map in arbitrary order. The tool versions remain in model.mil.
    model.user_defined_metadata.clear()
    package = target.with_suffix(".mlpackage")
    model.save(str(package))
    # Xcode records a digest of the input protobuf, including its map order.
    program = package / "Data/com.apple.CoreML/model.mlmodel"
    program.write_bytes(model.get_spec().SerializeToString(deterministic=True))
    subprocess.run(["xcrun", "coremlcompiler", "compile", str(package), str(target.parent)],
                   check=True)
    metadata = target / "metadata.json"
    [description] = json.loads(metadata.read_bytes())
    for key, name, shape in [("inputSchema", "image", IMAGE), ("outputSchema", "logits", LOGITS)]:
        [tensor] = description[key]
        if (tensor["name"] != name or tensor["dataType"] != "Float32" or
                tuple(json.loads(tensor["shape"])) != shape or tensor["type"] != "MultiArray"):
            raise ValueError(f"Unexpected Core ML tensor for {name}")
    metadata.unlink()  # Xcode inspection output. Ship the same runtime files as the v1 models.
    compiled = ct.models.CompiledMLModel(str(target), compute_units=ct.ComputeUnit.ALL)
    return lambda value: compiled.predict({"image": value})["logits"]


def probabilities(scores):
    """Reject a different physical layout or invalid logits before the one class softmax."""
    if scores.shape != LOGITS or scores.dtype != np.float32 or not np.isfinite(scores).all():
        raise ValueError("Expected finite float32 NHWC logits with six classes")
    weights = np.exp(scores - scores.max(axis=-1, keepdims=True))
    return weights / weights.sum(axis=-1, keepdims=True)


def verify(reference, converted):
    """Compare every class at the same pixel in two asymmetric RGB patterns."""
    maxima = np.zeros(len(LABELS))
    y, x = np.indices((256, 256))
    for height, width in [(173, 307), (307, 173)]:
        # Sample the pattern at pixel centers. The three channels vary independently.
        u = (2 * x + 1) * width // 512
        v = (2 * y + 1) * height // 512
        rgb = np.stack((u + v * 2, u // 17 * 31 + v, u * 3 - v), axis=-1) % 256
        pixels = rgb[None].astype(np.float32)
        expected = probabilities(reference((pixels - 127.5) / 127.5))
        actual = probabilities(converted(pixels / 127.5 - 1.0))
        maxima = np.maximum(maxima, np.max(np.abs(actual - expected), axis=(0, 1, 2)))
    print("Maximum absolute probability errors", dict(zip(LABELS, maxima.tolist())))
    if maxima.max() > MAX_ERROR:
        raise ValueError(f"Class probability error exceeds {MAX_ERROR}")


def main():
    """Write only a verified artifact to a new path. Never replace an existing model."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("source", type=Path)
    parser.add_argument("output_dir", type=Path)
    parser.add_argument("--onnx", type=Path, help="Verified Windows export for Core ML conversion")
    args = parser.parse_args()
    if os.environ.get("PYTHONHASHSEED") != "0":
        parser.error("Set PYTHONHASHSEED=0 for reproducible graph ordering")
    definition = Path(__file__).with_name("ai_mask_model_set_v2.json")
    windows = json.loads(definition.read_bytes())["platforms"]["windows-x86_64"]
    [onnx_digest] = [item["sha256"] for item in windows if item["path"] == "selfie_multiclass.onnx"]
    if args.onnx:
        check_digest(args.onnx, onnx_digest)
    filename = "selfie_multiclass.mlmodelc" if args.onnx else "selfie_multiclass.onnx"
    output = args.output_dir.resolve() / filename
    if output.exists():
        raise FileExistsError(output)
    reference = reference_model(args.source)
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as work:
        target = Path(work) / filename
        if args.onnx:
            converted = export_coreml(args.onnx, target)
        else:
            converted = export_onnx(args.source, target)
            check_digest(target, onnx_digest)
        verify(reference, converted)
        target.rename(output)


if __name__ == "__main__":
    main()
