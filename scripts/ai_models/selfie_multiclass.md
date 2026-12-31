# Rebuild the AI Mask portrait model

Use Google's [Selfie Multiclass model](https://huggingface.co/litert-community/MediaPipe-ImageSegmenter-Selfie-Multiclass)
under the Apache License 2.0. The source is the 16,371,837-byte float32 version 1 file.
Its SHA-256 is `c6748b1253a99067ef71f7e26ca71096cd449baefa8f101900ea23016507e0e0`.
The [v2 definition](ai_mask_model_set_v2.json) pins the two exports and the notice.
Keep all weights outside Git. Run each command from the repository root in a fresh work directory.

## Tensor layout

The source metadata specifies RGB with mean 127.5 and standard deviation 127.5.
Pass `(RGB8 - 127.5) / 127.5` as float32. All three graphs take NHWC
`[1,256,256,3]` and return NHWC float32 logits `[1,256,256,6]`.
The Core ML features are multi-arrays. The graphs do no image scaling or input normalization.
Apply softmax once on the last axis. The embedded labels in order are
`background`, `hair`, `body-skin`, `face-skin`, `clothes`, `others`.

| Format | Input | Output |
| --- | --- | --- |
| Google Lite and ONNX opset 17 | `input_29` | `Identity` |
| Compiled Core ML, macOS 13 or newer | `image` | `logits` |

The conversion sequence uses [OpenSkinRetouch](https://github.com/alfred8huang/OpenSkinRetouch/blob/2dcebc41cc372f5a36db6771536753bc9ed47db0/scripts/convert_mediapipe_skin_seg.py)
as a reference. AltRaw uses normalized float arrays on both platforms and compiles in float32.
Each conversion checks the physical tensors and the probabilities at all pixel positions.
The two patterns sample independent RGB channels at pixel centers on 173 × 307 and 307 × 173 grids.
The maximum absolute error for each class must be at most 0.0001 against the original Lite interpreter.
A bad input digest, changed tensor, nonfinite score or failed comparison stops the conversion.
The converter refuses to replace an existing output.

## Windows x86-64

Use CPython 3.11.15. Start with the six Windows files from AI Mask v1 r1 in `$d/win`.
The converter orders ONNX constants by first use to make their names reproducible.

```powershell
$d = 'build/tmp/skin_retouch'
New-Item -ItemType Directory -Force $d
curl.exe -fLsS https://storage.googleapis.com/mediapipe-models/image_segmenter/selfie_multiclass_256x256/float32/1/selfie_multiclass_256x256.tflite -o "$d/selfie.tflite"
uv venv --python 3.11.15 "$d/env"
$py = "$d/env/Scripts/python.exe"
uv pip install --python $py tensorflow==2.15.1 tf2onnx==1.16.1 onnx==1.16.1 onnxruntime==1.21.0 numpy==1.26.4 protobuf==3.20.3 flatbuffers==26.12.11
$env:PYTHONHASHSEED = '0'
$env:SELFIE_TFLITE = "$d/selfie.tflite"
& $py scripts/ai_models/convert_selfie_multiclass.py "$d/selfie.tflite" "$d/win"
& $py -m unittest discover -s scripts/ai_models/tests -p test_selfie_multiclass.py -v
```

## macOS arm64

Use CPython 3.13.7 and Xcode 26.3 (17C529). Copy the same Lite file and the checked Windows
`selfie_multiclass.onnx` into `build/tmp/skin_retouch/` on the Mac.
The compiler includes a digest of the input protobuf. The converter sorts the protobuf maps
and removes the converter's unordered metadata before compilation.
It checks the compiler's tensor descriptions and loads the compiled directory with all compute units enabled.

```sh
d=build/tmp/skin_retouch
python3.13 -m venv "$d/env"
"$d/env/bin/pip" install coremltools==9.0 ai-edge-litert==2.1.6 numpy==2.2.6 onnx==1.18.0 torch==2.7.0 torchvision==0.22.0 onnx2torch==1.5.15 protobuf==7.37.1
export PYTHONHASHSEED=0 SELFIE_TFLITE="$d/selfie.tflite"
"$d/env/bin/python" scripts/ai_models/convert_selfie_multiclass.py "$d/selfie.tflite" "$d/mac" --onnx "$d/selfie_multiclass.onnx"
"$d/env/bin/python" -m unittest discover -s scripts/ai_models/tests -p test_selfie_multiclass.py -v
```

## Local packages

Copy the compiled `selfie_multiclass.mlmodelc` directory beside the v1 r1 Mac models in
`$d/mac` on Windows. Put a signed base feed with AI Mask v1 in `$d/base`.
Use the regular packaging environment with py7zr 1.1.0 and cryptography.
The command verifies the base signature, carries v1 unchanged, checks each v2 file,
then extracts and checks each new archive. It writes an unsigned local manifest.
Use the model release process for publication.

```powershell
python scripts/ai_models/prepare_ai_model_packages.py --definition scripts/ai_models/ai_mask_model_set_v2.json --windows-source "$d/win" --macos-source "$d/mac" --base-feed "$d/base" --output-dir "$d/local"
python -m unittest discover -s scripts/ai_models/tests -p test_ai_model_packages.py
```
