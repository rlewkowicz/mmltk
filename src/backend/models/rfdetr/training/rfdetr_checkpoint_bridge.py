#!/usr/bin/env python3

import argparse
import json
from collections import OrderedDict
from pathlib import Path

import numpy as np
import torch


## Selects raw NumPy element encodings for bridge files, preserving bfloat16 bits as unsigned 16-bit
## words.
DTYPE_TO_NUMPY = {
    "float16": np.float16,
    "bfloat16": np.uint16,
    "float32": np.float32,
    "float64": np.float64,
    "bool": np.bool_,
    "uint8": np.uint8,
    "int8": np.int8,
    "int16": np.int16,
    "int32": np.int32,
    "int64": np.int64,
}

## Maps supported manifest dtype strings to the corresponding Torch tensor types.
DTYPE_TO_TORCH = {
    "float16": torch.float16,
    "bfloat16": torch.bfloat16,
    "float32": torch.float32,
    "float64": torch.float64,
    "bool": torch.bool,
    "uint8": torch.uint8,
    "int8": torch.int8,
    "int16": torch.int16,
    "int32": torch.int32,
    "int64": torch.int64,
}


## Returns the bridge spelling of a tensor dtype and raises on unsupported types.
def _tensor_dtype_name(tensor: torch.Tensor) -> str:
    for name, dtype in DTYPE_TO_TORCH.items():
        if tensor.dtype == dtype:
            return name
    raise RuntimeError(f"unsupported RF-DETR checkpoint tensor dtype: {tensor.dtype}")


## Loads a trusted pickle on CPU, keeping only model entries in Lightning envelopes and rejecting
## empty or colliding normalized names.
def _load_checkpoint_root(checkpoint_path: Path):
    checkpoint = torch.load(str(checkpoint_path), map_location="cpu", weights_only=False)
    if not isinstance(checkpoint, dict):
        state_dict_fn = getattr(checkpoint, "state_dict", None)
        if callable(state_dict_fn):
            model = state_dict_fn()
            if isinstance(model, dict):
                checkpoint = {"model": model}
        if not isinstance(checkpoint, dict):
            raise RuntimeError(
                "RF-DETR checkpoint root is neither a dict nor a module with state_dict(): "
                f"{checkpoint_path} ({type(checkpoint).__name__})"
            )
    model = checkpoint.get("model")
    lightning = False
    if not isinstance(model, dict):
        model = checkpoint.get("state_dict")
        if isinstance(model, dict):
            lightning = any(isinstance(name, str) and name.startswith("model.") for name in model)
            if "args" not in checkpoint and "hyper_parameters" in checkpoint:
                checkpoint["args"] = checkpoint["hyper_parameters"]
        elif all(isinstance(name, str) and isinstance(tensor, torch.Tensor) for name, tensor in checkpoint.items()):
            model = checkpoint
            checkpoint = {}
        else:
            raise RuntimeError(f"RF-DETR checkpoint is missing dict['model'] or dict['state_dict']: {checkpoint_path}")
    normalized = OrderedDict()
    for name, tensor in model.items():
        if not isinstance(name, str) or not name:
            raise RuntimeError(f"invalid RF-DETR checkpoint tensor entry: {name!r}")
        if lightning:
            # PTL owns non-model state too. Only its model member is imported,
            # following the pinned upstream loader's envelope contract.
            if not name.startswith("model."):
                continue
            name = name[len("model."):]
            if name.startswith("_orig_mod."):
                name = name[len("_orig_mod."):]
        if not isinstance(tensor, torch.Tensor):
            raise RuntimeError(f"RF-DETR checkpoint entry is not a tensor: {name}")
        if not name or name in normalized:
            raise RuntimeError(f"RF-DETR checkpoint tensor-name collision after normalization: {name!r}")
        normalized[name] = tensor
    if not normalized:
        raise RuntimeError(f"RF-DETR checkpoint has no model tensors: {checkpoint_path}")
    checkpoint["model"] = normalized
    return checkpoint


## Reads a checkpoint argument from a dictionary or attribute and returns None when absent.
def _checkpoint_arg_value(args_obj, name: str):
    if args_obj is None:
        return None
    if isinstance(args_obj, dict):
        return args_obj.get(name)
    return getattr(args_obj, name, None)


## Recognizes both Python and NumPy boolean scalar values.
def _is_bool_like(value) -> bool:
    return isinstance(value, (bool, np.bool_))


## Converts only boolean scalars to Python bool and returns None otherwise.
def _coerce_bool(value):
    if _is_bool_like(value):
        return bool(value)
    return None


## Converts integer and whole-valued floating scalars to Python integers while excluding booleans.
def _coerce_int(value):
    if _is_bool_like(value):
        return None
    if isinstance(value, (int, np.integer)):
        return int(value)
    if isinstance(value, (float, np.floating)) and float(value).is_integer():
        return int(value)
    return None


## Converts numeric Python and NumPy scalars to float while excluding booleans.
def _coerce_float(value):
    if _is_bool_like(value):
        return None
    if isinstance(value, (int, float, np.integer, np.floating)):
        return float(value)
    return None


## Retains topology evidence for native validation and checks query bounds and up to 256 class names
## of at most 256 UTF-8 bytes each.
def _extract_checkpoint_metadata(checkpoint, scalars: dict) -> dict:
    args_obj = checkpoint.get("args")
    # Retain the external envelope; native admission owns supported topology.
    # Tensor-derived facts are independently cross-checked there.
    metadata = {}
    topology_fields = (
        "encoder", "out_feature_indexes", "projector_scale", "vit_encoder_num_layers",
        "position_embedding", "decoder_norm", "decoder_norm_type", "layer_norm", "rms_norm",
        "two_stage", "encoder_only", "backbone_only", "num_channels", "num_feature_levels",
        "dropout", "drop_path", "drop_path_rate", "use_grouppose_keypoints", "num_keypoints_per_class",
        "num_decoder_registers", "num_registers", "num_register_tokens", "dual_projector",
        "dual_projector_kp_only", "mask_downsample_ratio", "window_block_indexes",
        "num_windows", "sa_nheads", "ca_nheads", "bbox_reparam", "lite_refpoint_refine",
        "grouppose_keypoint_dim_downscale", "keypoint_cross_attn", "inter_instance_kp_attn",
        "dec_layers", "hidden_dim", "patch_size", "positional_encoding_size", "group_detr",
        "dim_feedforward", "dec_n_points",
    )
    topology = _checkpoint_arg_value(args_obj, "external_topology") or {}
    if not isinstance(topology, dict):
        raise RuntimeError("invalid retained RF-DETR topology evidence")
    topology = dict(topology)
    for name in topology_fields:
        value = _checkpoint_arg_value(args_obj, name)
        if isinstance(value, tuple):
            value = list(value)
        if isinstance(value, (np.bool_, np.integer, np.floating)):
            value = value.item()
        if value is not None:
            topology[name] = value
    retained = checkpoint.get("native_configuration", _checkpoint_arg_value(args_obj, "native_configuration"))
    if retained is not None:
        metadata["native_configuration"] = retained
    metadata["external_topology"] = topology
    layout = checkpoint.get("class_layout")
    if layout is not None:
        if not isinstance(layout, dict):
            raise RuntimeError("RF-DETR class_layout must be a canonical object")
        metadata["class_layout"] = layout
    class_names = checkpoint.get("class_names", _checkpoint_arg_value(args_obj, "class_names"))
    if class_names is not None:
        if not isinstance(class_names, (list, tuple)) or len(class_names) > 256 or any(
            not isinstance(name, str) or len(name.encode("utf-8")) > 256 or "\0" in name for name in class_names
        ):
            raise RuntimeError("RF-DETR class-name evidence exceeds its supported schema")
        metadata["class_name_evidence"] = list(class_names)
    coercers = {"bool": _coerce_bool, "int": _coerce_int, "float": _coerce_float, "query": _coerce_int}
    for name, kind in scalars.items():
        raw_value = _checkpoint_arg_value(args_obj, name)
        if raw_value is None:
            continue
        value = coercers[kind](raw_value)
        if kind == "query" and (value is None or value <= 0):
            raise RuntimeError(f"RF-DETR checkpoint {name} must be a positive integer")
        if name.startswith("topology_") and value is None:
            raise RuntimeError(f"invalid retained RF-DETR topology evidence: {name}")
        if value is not None:
            metadata[name] = value
    if (
        "num_queries" in metadata
        and "num_select" in metadata
        and metadata["num_select"] > metadata["num_queries"]
    ):
        raise RuntimeError("RF-DETR checkpoint num_select must not exceed num_queries")
    return metadata


## Exports trusted checkpoint tensors as contiguous binary files beneath the manifest directory with
## ordered shape and metadata records.
def export_upstream(args: argparse.Namespace) -> None:
    checkpoint = _load_checkpoint_root(Path(args.input))
    metadata = _extract_checkpoint_metadata(checkpoint, args.metadata_scalars)
    model = checkpoint["model"]
    tensor_dir = Path(args.tensor_dir)
    tensor_dir.mkdir(parents=True, exist_ok=True)

    state_dict = []
    for index, (name, tensor) in enumerate(model.items()):
        if not isinstance(tensor, torch.Tensor):
            raise RuntimeError(f"RF-DETR checkpoint entry is not a tensor: {name}")
        prepared = tensor.detach().cpu().contiguous()
        tensor_path = tensor_dir / f"entry_{index:06d}.bin"
        dtype_name = _tensor_dtype_name(prepared)
        if dtype_name == "bfloat16":
            prepared.view(torch.uint16).numpy().tofile(tensor_path)
        else:
            prepared.numpy().tofile(tensor_path)
        state_dict.append(
            {
                "name": str(name),
                "tensor_path": str(tensor_path.relative_to(Path(args.manifest).parent)),
                "dtype": dtype_name,
                "sizes": list(prepared.shape),
            }
        )

    if not state_dict:
        raise RuntimeError(f"RF-DETR checkpoint state_dict is empty: {args.input}")

    manifest = {"state_dict": state_dict}
    if metadata:
        manifest["metadata"] = metadata
    manifest_path = Path(args.manifest)
    manifest_path.parent.mkdir(parents=True, exist_ok=True)
    manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")


## Reconstructs CPU tensors from a nonempty bridge manifest and saves a Torch checkpoint with class
## layout separate from arguments.
def write_upstream(args: argparse.Namespace) -> None:
    manifest_path = Path(args.manifest)
    payload = json.loads(manifest_path.read_text(encoding="utf-8"))
    entries = payload.get("state_dict")
    if not isinstance(entries, list) or not entries:
        raise RuntimeError(f"RF-DETR checkpoint manifest is missing state_dict entries: {manifest_path}")

    model = OrderedDict()
    for entry in entries:
        if not isinstance(entry, dict):
            raise RuntimeError(f"RF-DETR checkpoint manifest entry is not an object: {manifest_path}")
        name = entry.get("name")
        tensor_path = entry.get("tensor_path")
        dtype_name = entry.get("dtype")
        sizes = entry.get("sizes")
        if (
            not isinstance(name, str)
            or not isinstance(tensor_path, str)
            or not isinstance(dtype_name, str)
            or not isinstance(sizes, list)
        ):
            raise RuntimeError(
                f"RF-DETR checkpoint manifest entry is missing name/tensor_path/dtype/sizes: {manifest_path}"
            )
        if dtype_name not in DTYPE_TO_NUMPY or dtype_name not in DTYPE_TO_TORCH:
            raise RuntimeError(f"unsupported RF-DETR checkpoint tensor dtype: {dtype_name}")
        np_array = np.fromfile((manifest_path.parent / tensor_path).resolve(), dtype=DTYPE_TO_NUMPY[dtype_name])
        expected_shape = tuple(int(size) for size in sizes)
        if dtype_name == "bfloat16":
            tensor = torch.from_numpy(np_array.reshape(expected_shape)).view(torch.bfloat16).clone()
        else:
            tensor = torch.from_numpy(np_array.reshape(expected_shape)).to(DTYPE_TO_TORCH[dtype_name]).clone()
        model[name] = tensor.cpu().contiguous()

    output_path = Path(args.output)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    metadata = payload.get("metadata", {})
    checkpoint = {"model": model, "args": {key: value for key, value in metadata.items() if key != "class_layout"}}
    if "class_layout" in metadata:
        checkpoint["class_layout"] = metadata["class_layout"]
    torch.save(checkpoint, str(output_path))


## Defines the required export and write subcommands, parsing the export scalar policy from JSON.
def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description="RF-DETR upstream checkpoint bridge")
    subparsers = parser.add_subparsers(dest="command", required=True)

    export_parser = subparsers.add_parser("export-upstream")
    export_parser.add_argument("--input", required=True)
    export_parser.add_argument("--metadata-scalars", type=json.loads, required=True)
    export_parser.add_argument("--manifest", required=True)
    export_parser.add_argument("--tensor-dir", required=True)
    export_parser.set_defaults(func=export_upstream)

    write_parser = subparsers.add_parser("write-upstream")
    write_parser.add_argument("--output", required=True)
    write_parser.add_argument("--manifest", required=True)
    write_parser.set_defaults(func=write_upstream)

    return parser


## Dispatches the selected bridge command and returns zero on completion, propagating conversion
## errors.
def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    args.func(args)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
