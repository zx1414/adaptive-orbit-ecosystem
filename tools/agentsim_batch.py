"""Dense NumPy batches for the agentsim research executable (ASB1)."""

from __future__ import annotations

import struct
from dataclasses import dataclass

import numpy as np

if __package__:
    from .agentsim_env import _ResearchProcess
else:
    from agentsim_env import _ResearchProcess

SENSOR_DIM = 24
ACTION_DIM = 4

# src/app/ResearchEpisode.cpp sends the header, current observations and
# previous outcomes, in that order. Keep IDs as integers even for float models.
_HEADER = struct.Struct("<4sIQ6I6d")
_COUNT = struct.Struct("<I")
_OBS = np.dtype([
    ("id", "<u8"), ("energy", "<f8"), ("sensors", "<f8", SENSOR_DIM),
    ("food_ids", "<u8", 3), ("food_distances", "<f8", 3), ("bite_radius", "<f8"),
    ("food_is_spore", "?", 3), ("_pad", "V5"),
])
_OUTCOME = np.dtype([
    ("id", "<u8"), ("energy_before", "<f8"), ("energy_after", "<f8"),
    ("material_taken", "<f8"), ("energy_absorbed", "<f8"), ("alive", "?"), ("_pad", "V7"),
])


@dataclass(frozen=True, slots=True)
class BatchFrame:
    tick: int
    terminated: bool
    truncated: bool
    audit_ok: bool
    world: dict[str, int | float]
    observations: np.ndarray
    outcomes: np.ndarray

    @property
    def ids(self) -> np.ndarray:
        return self.observations["id"]

    @property
    def sensors(self) -> np.ndarray:
        """Writable, contiguous float32 [current agents, 24] for torch.from_numpy."""
        return self.observations["sensors"].astype(np.float32, order="C")

    @property
    def birth_ids(self) -> np.ndarray:
        # The simulator preserves survivor order and appends new agents.
        if self.tick == 0:
            return self.ids[:0]
        return self.ids[np.count_nonzero(self.outcomes["alive"]):]

    @property
    def next_indices(self) -> np.ndarray:
        """For each previous action row, the current row, or -1 on death."""
        alive = self.outcomes["alive"]
        return np.where(alive, np.cumsum(alive, dtype=np.int64) - 1, -1)


class AgentSimBatchEnv(_ResearchProcess[BatchFrame]):
    """One episode with a varying population. Each step consumes all rows."""

    _mode = "--research-binary"

    def step(self, actions: np.ndarray) -> BatchFrame:
        frame = self.frame
        if frame is None or frame.terminated or frame.truncated or not frame.audit_ok:
            raise RuntimeError("Call reset before stepping an episode.")
        if np.iscomplexobj(actions):
            raise ValueError("Actions must be real numbers.")
        actions = np.asarray(actions, dtype="<f8", order="C")
        shape = (len(frame.ids), ACTION_DIM)
        if actions.shape != shape:
            raise ValueError(f"Expected actions of shape {shape}, got {actions.shape}.")
        if not (actions.min() >= -1 and actions.max() <= 1 and actions[:, 2:].min() >= 0):
            raise ValueError("Expected finite directions in [-1,1], speed and boost in [0,1].")
        try:
            self.process.stdin.write(_COUNT.pack(shape[0]))
            self.process.stdin.write(actions)
            self.process.stdin.flush()
            self.frame = self._read()
        except BaseException:
            self.close()
            raise
        return self.frame

    def _read(self) -> BatchFrame:
        stream = self.process.stdout
        header = stream.read(_HEADER.size)
        if len(header) != _HEADER.size:
            raise RuntimeError("Missing binary research header. Rebuild agentsim and check the scenario.")
        (magic, flags, tick, rows, previous, dim, nuclei, cyano, spores, energy, nutrient,
         debris, injected, dissipated, residual) = _HEADER.unpack(header)
        if magic != b"ASB1" or dim != SENSOR_DIM or max(rows, previous) > 10_000:
            raise RuntimeError("Invalid or unsupported binary research header.")
        if previous != (0 if self.frame is None else len(self.frame.ids)):
            raise RuntimeError("Outcome count does not match the previous observation.")
        offset = rows * _OBS.itemsize
        data = bytearray(offset + previous * _OUTCOME.itemsize)
        if stream.readinto(data) != len(data):
            raise RuntimeError("Incomplete binary research frame.")
        observations = np.frombuffer(data, _OBS, count=rows)
        outcomes = np.frombuffer(data, _OUTCOME, count=previous, offset=offset)
        world = dict(nuclei=nuclei, cyano=cyano, spores=spores, energy=energy, nutrient=nutrient,
                     debris=debris, injected=injected, dissipated=dissipated, matter_residual=residual)
        return BatchFrame(tick, bool(flags & 1), bool(flags & 2), bool(flags & 4),
                          world, observations, outcomes)
