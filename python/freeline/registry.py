"""
Loads a YAML registry of providers and registers them with the Gateway.

The YAML format is documented in providers/registry.yaml. Keys live in
environment variables (named per provider) so the YAML can be checked in
without secrets.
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
    limits: dict[str, int] = field(default_factory=dict)
    concurrent_cap: int = 0

    @property
    def api_key(self) -> str | None:
        return os.environ.get(self.api_key_env)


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
            limits         = p.get("limits", {}),
            concurrent_cap = int(p.get("concurrent_cap", 0)),
        ))
    return out


def install_registry(gw: Gateway, providers: list[ProviderConfig]) -> list[ProviderConfig]:
    """
    Registers every provider that has its API key in the environment.
    Returns the list of providers that were actually installed (had a key).
    """
    installed = []
    for pc in providers:
        if not pc.api_key:
            continue
        gw.register_provider(pc.name, equiv_class=pc.equiv_class)
        caps = {_LIMIT_KEYS[k]: v for k, v in pc.limits.items() if k in _LIMIT_KEYS}
        gw.register_key(
            pc.name,
            label=f"{pc.name}-main",
            api_key=pc.api_key,
            caps=caps,
            concurrent_cap=pc.concurrent_cap,
        )
        installed.append(pc)
    return installed
