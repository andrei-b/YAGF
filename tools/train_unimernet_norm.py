"""Adapt UniMERNet's last decoder layer with the encoder and embeddings frozen."""
import argparse
import json
import re
import shutil
import sys
from pathlib import Path
import numpy as np
import torch
from PIL import Image
from safetensors import safe_open
from safetensors.torch import save_file
from transformers import VisionEncoderDecoderModel
from transformers.modeling_outputs import BaseModelOutput


class LowRankUpdate(torch.nn.Module):
    def __init__(self, weight, rank):
        super().__init__()
        outputs, inputs = weight.shape
        self.down = torch.nn.Parameter(weight.new_empty(rank, inputs))
        self.up = torch.nn.Parameter(weight.new_zeros(outputs, rank))
        torch.nn.init.kaiming_uniform_(self.down, a=5 ** .5)

    def forward(self, weight):
        return weight + self.up @ self.down


parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("source", type=Path, help="MinerU source tree")
parser.add_argument("weights", type=Path)
parser.add_argument("manifest", type=Path, help="Training rows with relative image paths and LaTeX")
parser.add_argument("output", type=Path)
parser.add_argument("--rank", type=int, default=0, help="Rank of the last cross-attention query and value updates")
parser.add_argument("--epochs", type=int, default=1)
parser.add_argument("--learning-rate", type=float, default=0.00015)
parser.add_argument("--threads", type=int, default=1)
args = parser.parse_args()
if min(args.epochs, args.learning_rate, args.threads) <= 0 or args.rank < 0:
    parser.error("Epochs, learning rate and threads must be positive and rank cannot be negative")
sys.path.insert(0, str(args.source.resolve()))
from mineru.model.mfr.unimernet.unimernet_hf import UnimernetModel
base = args.weights.resolve()
data = args.manifest.resolve().parent
torch.set_num_threads(args.threads)
torch.set_num_interop_threads(1)
torch.manual_seed(29)
if args.output.exists() and any(args.output.iterdir()):
    parser.error("Output directory must be empty to avoid mixing checkpoints")
model = UnimernetModel.from_pretrained(str(base), local_files_only=True).eval()
model.requires_grad_(False)
layer = model.decoder.model.decoder.layers[-1]
layer.final_layer_norm.requires_grad_(True)
changed = {name for name, weight in model.named_parameters() if weight.requires_grad}
projections = []
if args.rank:
    module_names = {module: name for name, module in model.named_modules()}
    projections = [layer.encoder_attn.q_proj, layer.encoder_attn.v_proj]
    for projection in projections:
        if args.rank > min(projection.weight.shape):
            parser.error("Rank exceeds a projection dimension")
        changed.add(module_names[projection] + ".weight")
        torch.nn.utils.parametrize.register_parametrization(
            projection, "weight", LowRankUpdate(projection.weight, args.rank))
trainable = [weight for weight in model.parameters() if weight.requires_grad]
optim = torch.optim.AdamW(trainable, lr=args.learning_rate, weight_decay=0.01)
rows = json.loads(args.manifest.read_text())
examples = []
for row in rows:
    if row["split"] != "train":
        raise ValueError("Training manifest includes a non-training example")
    label = re.sub(r"\\(?:begin|end)\{(?:equation\*?|displaymath)\}", "", row["latex"]).strip()
    for left, right in ((r"\(", r"\)"), (r"\[", r"\]"), ("$$", "$$"), ("$", "$")):
        if label.startswith(left) and label.endswith(right) and len(label) > len(left) + len(right):
            label = label[len(left):-len(right)].strip()
            break
    if not label:
        continue
    ids = model.tokenizer.tokenizer(label, return_tensors="pt").input_ids
    if 1 < ids.shape[1] <= 256:
        examples.append((row["image"], ids))
if not examples:
    raise ValueError("No training example fits the token limit")

random = np.random.default_rng(29)
encoder_cache = {}
losses = []
for epoch in range(1, args.epochs + 1):
    random.shuffle(examples)
    epoch_losses = []
    for index, (path, ids) in enumerate(examples, start=1):
        hidden = encoder_cache.get(path)
        if hidden is None:
            with Image.open(data / path) as image:
                pixels = model.transform(np.asarray(image.convert("RGB")))[None]
            if pixels.shape[1] == 1:
                pixels = pixels.repeat(1, 3, 1, 1)
            with torch.no_grad():
                hidden = model.get_encoder()(pixel_values=pixels, return_dict=True).last_hidden_state
            if args.epochs > 1:
                encoder_cache[path] = hidden
        outputs = VisionEncoderDecoderModel.forward(
            model, encoder_outputs=BaseModelOutput(last_hidden_state=hidden),
            decoder_input_ids=ids[:, :-1], use_cache=False)
        loss = torch.nn.functional.cross_entropy(outputs.logits.flatten(0, 1), ids[:, 1:].flatten())
        if not torch.isfinite(loss):
            raise ValueError(f"Non-finite training loss for {path}")
        optim.zero_grad()
        loss.backward()
        torch.nn.utils.clip_grad_norm_(trainable, 1.0)
        optim.step()
        value = float(loss.detach())
        losses.append((path, value))
        epoch_losses.append(value)
        if index % 10 == 0 or index == len(examples):
            print(f"Epoch {epoch}/{args.epochs}, {index}/{len(examples)} crops, "
                  f"mean token loss {np.mean(epoch_losses):.4f}", flush=True)

for projection in projections:
    torch.nn.utils.parametrize.remove_parametrizations(projection, "weight", leave_parametrized=True)
dest = args.output
dest.mkdir(parents=True, exist_ok=True)
trained = {name: weight.detach().contiguous() for name, weight in model.named_parameters() if name in changed}
with safe_open(base / "model.safetensors", framework="pt") as old:
    if not trained.keys() <= set(old.keys()):
        raise ValueError("Trained parameters are missing from the original checkpoint")
    weights = {k: trained[k] if k in trained else old.get_tensor(k) for k in old.keys()}
    save_file(weights, str(dest / "model.safetensors.tmp"), metadata=old.metadata())
(dest / "model.safetensors.tmp").replace(dest / "model.safetensors")
for path in base.glob("*.json"):
    shutil.copyfile(path, dest / path.name)
fit = {
    "losses": losses,
    "parameters": list(trained),
    "rank": args.rank,
    "epochs": args.epochs,
    "learning_rate": args.learning_rate,
    "training_crops": len(examples),
    "trainable_parameters": sum(weight.numel() for weight in trainable),
}
(dest / "fit.json").write_text(json.dumps(fit, indent=2) + "\n")
print(f"Fitted {len(examples)} crops over {args.epochs} epoch(s)")
