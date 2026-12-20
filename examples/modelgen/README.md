# TinyMLDelta Model Generator Demo

This folder contains a small helper script that generates two simple
TensorFlow Lite models:

- `base.tflite` – initial version
- `target.tflite` – same architecture, with noise added to the last layer's weights

This lets you test TinyMLDelta *end-to-end* without writing ML code.

## Requirements

Create (or reuse) a Python environment and install dependencies:

```bash
python3 -m venv .venv
source .venv/bin/activate
pip install --upgrade pip
pip install "tensorflow>=2.10"
pip install -r cli/requirements.txt  # if you have the TinyMLDelta repo
```

At minimum, you need TensorFlow.

## Generate the models

From the TinyMLDelta repo root:

```bash
python3 examples/modelgen/make_models.py --out-dir /tmp/models
```

It prints the TensorFlow version and the seed, then the size of each model.
`--seed N` (default 0) sets the initial weights and the noise; `--out-dir`
(default: the current directory) is where the two files go.

## The committed models

`base.tflite` and `target.tflite` are committed (67,664 B each), so the POSIX
demo and the patch sizes in the top-level README do not depend on your
TensorFlow version. They were made with `make_models.py --seed 0` and
TensorFlow 2.21.0. With that seed and version the script writes the same
bytes again; another version may convert them differently and give other
patch sizes. `tests/python/test_readme_numbers.py` checks the README's
table against the committed pair and, with TensorFlow 2.21.0 installed, that
the script reproduces it.

`examples/posix/run_demo.sh --regen-models` writes new models to
`examples/posix/regen/` and runs the demo on those, leaving the committed
pair as it is.
