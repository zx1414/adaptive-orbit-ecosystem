"""Train a foraging policy by imitation and test it in new agentsim worlds."""

from __future__ import annotations

import argparse
import json
from pathlib import Path

import numpy as np
import torch
from torch import nn

from agentsim_batch import AgentSimBatchEnv, BatchFrame, SENSOR_DIM


def make_model() -> nn.Sequential:
    return nn.Sequential(
        nn.Linear(SENSOR_DIM + 6, 64), nn.ReLU(),
        nn.Linear(64, 64), nn.ReLU(),
        nn.Linear(64, 3),
    )


def features(frame: BatchFrame) -> np.ndarray:
    """Sensor v1, three distances in bite radii, and three spore indicators."""
    obs = frame.observations
    radius = np.maximum(obs["bite_radius"][:, None], 1e-6)
    ratios = np.minimum(obs["food_distances"] / radius, 3.0)
    ratios[obs["food_ids"] == 0] = 4.0  # outside the range of visible targets
    return np.concatenate((obs["sensors"], ratios, obs["food_is_spore"]),
                          axis=1, dtype=np.float32)


def teacher(frame: BatchFrame) -> np.ndarray:
    """Prefer nearby spores and stop inside the bite radius. Only use visible rows."""
    obs = frame.observations
    distance = obs["food_distances"]
    cost = distance * np.where(obs["food_is_spore"], 0.65, 1.0)
    cost[obs["food_ids"] == 0] = np.inf
    row = np.arange(len(obs))
    target = cost.argmin(axis=1)
    direction = obs["sensors"][:, :6].reshape(-1, 3, 2)[row, target]
    d = distance[row, target]
    radius = obs["bite_radius"]
    speed = np.where(d <= radius * 0.85, 0.0, np.clip((d - radius * 0.5) / 22.0, 0.18, 1.0))
    return np.column_stack((direction, speed)).astype(np.float32)


def cruise(frame: BatchFrame) -> np.ndarray:
    # Same deterministic exploration for every policy when food is out of view.
    heading = frame.ids * 2.39996323 + (frame.tick // 80) * 1.61803399
    actions = np.zeros((len(frame.ids), 4))
    actions[:, 0] = np.cos(heading)
    actions[:, 1] = np.sin(heading)
    actions[:, 2] = 0.65
    return actions


@torch.inference_mode()
def predict(model: nn.Module, inputs: np.ndarray) -> np.ndarray:
    device = next(model.parameters()).device
    y = model(torch.from_numpy(inputs).to(device)).cpu().numpy()
    return np.clip(y, [-1.0, -1.0, 0.0], 1.0)


def rollout(env, settings, seed, policy, samples=None):
    frame = env.reset(seed, audit=True, **settings)
    absorbed = 0.0
    births = deaths = steps = 0
    while True:
        if not frame.audit_ok:
            raise RuntimeError(f"Energy audit failed at seed {seed}, tick {frame.tick}")
        if frame.terminated or frame.truncated:
            break
        actions = cruise(frame)
        visible = frame.observations["food_ids"][:, 0] != 0
        if visible.any() and policy != "cruise":
            if policy == "teacher":
                y = teacher(frame)[visible]
                if samples is not None:
                    samples.append((features(frame)[visible], y))
            else:
                y = predict(policy, features(frame)[visible])
            actions[visible, :3] = y
        frame = env.step(actions)
        steps += len(actions)
        births += len(frame.birth_ids)
        deaths += int(np.count_nonzero(~frame.outcomes["alive"]))
        absorbed += float(frame.outcomes["energy_absorbed"].sum())
    return dict(seed=seed, ticks=frame.tick, agent_steps=steps, absorbed=absorbed,
                alive=len(frame.ids), births=births, deaths=deaths, extinct=frame.terminated)


def train(samples, epochs, device):
    if not samples:
        raise ValueError("No food observed. Increase ticks, nuclei or cyano.")
    x, y = (torch.from_numpy(np.concatenate(values)).to(device) for values in zip(*samples))
    model = make_model().to(device)
    optimizer = torch.optim.Adam(model.parameters(), lr=0.003)
    # Penalize speed errors more strongly. Small turns are less costly than
    # missing the low-speed window for feeding.
    scale = x.new_tensor([1.0, 1.0, 2.0])
    history = []
    for epoch in range(epochs + 1):
        if epoch:
            for idx in torch.randperm(len(x), device=device).split(256):
                loss = ((model(x[idx]) - y[idx]) * scale).square().mean()
                optimizer.zero_grad(set_to_none=True)
                loss.backward()
                optimizer.step()
        with torch.no_grad():
            mse = (model(x) - y).square().mean().item()
        if not np.isfinite(mse):
            raise RuntimeError("Training produced non-finite values.")
        history.append(mse)
    print(f"Training rows {len(x):,}    MSE {history[0]:.5f} -> {history[-1]:.5f}")
    return model.cpu().state_dict(), dict(samples=len(x), mse=history)


def load_model(path, device="cpu"):
    checkpoint = torch.load(path, map_location="cpu", weights_only=True)
    if checkpoint["format"] != "agentsim-navigation-v1":
        raise ValueError("Unsupported navigation model.")
    model = make_model()
    model.load_state_dict(checkpoint["weights"])
    return model.to(device).eval(), checkpoint["training"]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--exe", default="build/agentsim.exe")
    parser.add_argument("--extensions-dir")
    parser.add_argument("--mod", default="standard")
    parser.add_argument("--seed", type=int, default=42, help="Training RNG seed")
    parser.add_argument("--train-seeds", type=int, nargs="+", default=[42, 43, 44, 45])
    parser.add_argument("--eval-seeds", type=int, nargs="+", default=[101, 102, 103])
    parser.add_argument("--ticks", type=int, default=500)
    parser.add_argument("--nuclei", type=int, default=24)
    parser.add_argument("--cyano", type=int, default=128)
    parser.add_argument("--epochs", type=int, default=12)
    parser.add_argument("--device", choices=("cpu", "cuda"), default="cpu")
    parser.add_argument("--output", type=Path, default=Path("build/navigation.pt"))
    parser.add_argument("--eval-only", action="store_true", help="Load --output and skip training")
    args = parser.parse_args()
    if args.output.suffix.lower() == ".json":
        parser.error("Choose a model file such as navigation.pt. The .json file is the report.")
    if min(args.epochs, args.ticks, args.nuclei) < 1 or args.cyano < 0:
        parser.error("Use positive epochs, ticks and nuclei, and nonnegative cyano.")
    if args.device == "cuda" and not torch.cuda.is_available():
        parser.error("CUDA is unavailable. Use --device cpu or a CUDA-enabled PyTorch environment.")
    torch.set_num_threads(1)
    torch.manual_seed(args.seed)
    settings = dict(scenario=args.mod, ticks=args.ticks, nuclei=args.nuclei, cyano=args.cyano)
    with AgentSimBatchEnv(args.exe, args.extensions_dir) as env:
        if not args.eval_only:
            if set(args.train_seeds) & set(args.eval_seeds):
                parser.error("Train and evaluation seeds must be disjoint.")
            samples = []
            for seed in args.train_seeds:
                rollout(env, settings, seed, "teacher", samples)
            weights, stats = train(samples, args.epochs, args.device)
            training = dict(**stats, seed=args.seed, seeds=args.train_seeds, settings=settings,
                            epochs=args.epochs, torch=str(torch.__version__), device=args.device)
            args.output.parent.mkdir(parents=True, exist_ok=True)
            torch.save(dict(format="agentsim-navigation-v1", weights=weights, training=training),
                       args.output)
        # Evaluate the actual reloaded weights in closed loop, never on training worlds.
        model, training = load_model(args.output, args.device)
        if set(training["seeds"]) & set(args.eval_seeds):
            parser.error("The checkpoint was trained on one of the evaluation seeds.")
        results = {}
        for name, policy in (("cruise", "cruise"), ("teacher", "teacher"), ("model", model)):
            runs = [rollout(env, settings, seed, policy) for seed in args.eval_seeds]
            results[name] = runs
            energy = np.mean([r["absorbed"] for r in runs])
            alive = np.mean([r["alive"] for r in runs])
            print(f"{name:8} mean absorbed {energy:8.2f}    mean final population {alive:.2f}")
    report = dict(training=training, evaluation=settings, runs=results)
    path = args.output.with_suffix(".json")
    path.write_text(json.dumps(report, indent=2, allow_nan=False) + "\n", encoding="utf-8")
    print(f"Model {args.output}    Report {path}")


if __name__ == "__main__":
    main()
