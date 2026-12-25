"""
Loads a YAML registry of providers and registers them with the Gateway.

Each provider can declare:
  - `limits`  : default per-request budget for that provider
  - `models`  : per-model overrides, mapping model-name → limits dict

A freeline "key" in the C core is used as a quota bucket, not a credential.
We register one bucket per (provider, model) so each model gets its own
counters — which is how real providers actually meter free tiers. If a request
comes in for a model not in the registry, the proxy falls back to the
provider-level default bucket labeled "default".
"""

from __future__ import annotations

import os
from dataclasses import dataclass, field
from pathlib import Path

import yaml

from freeline._core import Gateway, WindowKind


@dataclass
class ProviderConfig:
    name: str
    equiv_class: int
    api_key_env: str
    endpoint: str
    limits: dict[str, int] = field(default_factory=dict)       # default limits
    models: dict[str, dict[str, int]] = field(default_factory=dict)
    concurrent_cap: int = 0

    @property
    def api_key(self) -> str | None:
        return os.environ.get(self.api_key_env)

    def bucket_for_model(self, model: str | None) -> str:
        """Return the key label the proxy should pin to for this model.
        If the model isn't declared, use the provider's default bucket."""
        if model and model in self.models:
            return model
        return "default"


_LIMIT_KEYS = {
    "rpm":   WindowKind.RPM,
    "rpd":   WindowKind.RPD,
    "tpm":   WindowKind.TPM,
    "month": WindowKind.MONTH,
}


def load_registry(path: str | Path) -> list[ProviderConfig]:
    with open(path) as f:
        data = yaml.safe_load(f)
    out = []
    for p in data.get("providers", []):
        out.append(ProviderConfig(
            name           = p["name"],
            equiv_class    = int(p.get("equiv_class", 0)),
            api_key_env    = p["api_key_env"],
            endpoint       = p["endpoint"],
            limits         = p.get("limits", {}) or {},
            models         = p.get("models", {}) or {},
            concurrent_cap = int(p.get("concurrent_cap", 0)),
        ))
    return out


def _caps_from_dict(d: dict[str, int]) -> dict[WindowKind, int]:
    return {_LIMIT_KEYS[k]: v for k, v in d.items() if k in _LIMIT_KEYS}


def install_registry(gw: Gateway, providers: list[ProviderConfig]) -> list[ProviderConfig]:
    """
    Registers every provider that has its API key in the environment.
    One quota bucket per (provider, model). If the provider has a top-level
    `limits:` block, also registers a "default" bucket as the fallback for
    unknown models.

    Returns the list of providers that were actually installed.
    """
    installed = []
    for pc in providers:
        if not pc.api_key:
            continue
        gw.register_provider(pc.name, equiv_class=pc.equiv_class)

        # One bucket per declared model.
        for model_name, limits_dict in pc.models.items():
            gw.register_key(
                pc.name,
                label=model_name,
                api_key=pc.api_key,
                caps=_caps_from_dict(limits_dict),
                concurrent_cap=pc.concurrent_cap,
            )

        # Default bucket for unknown models (if the provider has default limits).
        if pc.limits:
            gw.register_key(
                pc.name,
                label="default",
                api_key=pc.api_key,
                caps=_caps_from_dict(pc.limits),
                concurrent_cap=pc.concurrent_cap,
            )

        installed.append(pc)
    return installed
