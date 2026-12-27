# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""One finding for the losses that negative prices pay for.

Three checks see the same problem from three sides: ``loss_arbitrage``
(loss booked above the loss model of the line), ``loss_thermal_cost``
(bus prices below ``-loss_thermal_cost``) and
``loss_thermal_cost_exposure`` (line-blocks where that cost no longer
guards).  :func:`join_loss_findings` gives one line with one amount, and
turns the lines of the three checks into its detail.

The cause is always the negative price, never the loss.  In a cascade
with a lossless level the cause is read there (:func:`lossless_cause`),
where no loss hides it.
"""

from __future__ import annotations

from typing import Any

from . import _loss_exposure
from ._finding import Finding
from ._loss_arbitrage import LossArbitrageReport

CHECK_ID = "fictitious_losses"
#: The checks joined in one finding.
JOINED = ("loss_arbitrage", "loss_thermal_cost", _loss_exposure.CHECK_ID)


_MAIN_CAUSE = "; main cause of the negative prices: "


def _cause_text(split: dict | None) -> str:
    """``user constraint X (93 % of the negative bus-hours)``."""
    if not split or split.get("status") != "OK":
        return ""
    top = split["causes"][0]
    share = 100.0 * top["bus_hours"] / split["bus_hours"]
    return (
        f"{top['kind']} {top['element']}".strip()
        + f" ({share:.0f} % of the negative bus-hours)"
    )


def join_loss_findings(findings: list[Finding], indicators: dict[str, Any]) -> None:
    """Add the finding and the indicator ``fictitious_losses``; the
    findings of :data:`JOINED` become INFO."""
    arbitrage = indicators.get("loss_arbitrage")
    if not isinstance(arbitrage, LossArbitrageReport):
        return  # redacted: the three checks keep their own line
    joined = [i for i, f in enumerate(findings) if f.check in JOINED]
    warns = any(findings[i].severity != "INFO" for i in joined)
    exposure = indicators.get(_loss_exposure.CHECK_ID) or {}
    exposed = int(exposure.get("exposed_cells") or 0)
    missing = exposure.get("missing", [])
    if missing and not warns:
        message = f"fictitious losses: not available ({', '.join(missing)} not written)"
    elif not warns:
        message = "fictitious losses: none"
    else:
        parts = [
            f"fictitious losses: {arbitrage.total_fictitious_mwh:.1f} MWh on "
            f"{len(arbitrage.diagnoses)} line(s), "
            + (
                f"cost not known ({', '.join(missing)} not written)"
                if missing
                else f"paid {arbitrage.total_usd:.0f} USD by the negative prices"
            )
        ]
        if arbitrage.diagnoses:
            worst = arbitrage.diagnoses[0]
            parts.append(f"worst line {worst.name} {worst.arbitrage_mwh:.1f} MWh")
        if exposed:
            parts.append(
                f"{exposed} line-block(s) priced below what loss_thermal_cost guards"
            )
        cause = _cause_text((indicators.get("negative_duals") or {}).get("price_split"))
        message = "; ".join(parts)
        if cause:
            message += _MAIN_CAUSE + cause
    for i in joined:
        old = findings[i]
        findings[i] = Finding(old.check, "INFO", old.message)
    at = joined[0] if joined else len(findings)
    findings.insert(at, Finding(CHECK_ID, "WARNING" if warns else "INFO", message))
    indicators[CHECK_ID] = {
        "status": "WARN" if warns else "N/A" if missing else "OK",
        "message": message,
        "lines": len(arbitrage.diagnoses),
        "fictitious_mwh": arbitrage.total_fictitious_mwh,
        "usd": None if missing else arbitrage.total_usd,
        "exposed_cells": exposed,
    }


def lossless_cause(
    findings: list[Finding], indicators: dict[str, Any], level: str, split: dict
) -> None:
    """Take the cause from *split*, the price split of the lossless level
    *level* of the same run."""
    own = indicators[CHECK_ID]
    cause = _cause_text(split)
    if cause:
        text = f"{cause}, read from the lossless level {level}"
    elif "causes" in split:
        text = f"the losses: no negative price in the lossless level {level}"
    else:
        return  # that level does not have the outputs
    head = own["message"].split(_MAIN_CAUSE)[0]
    own["message"] = f"{head}{_MAIN_CAUSE}{text}"
    own["lossless_level"] = {"name": level, "price_split": split}
    for i, old in enumerate(findings):
        if old.check == CHECK_ID:
            findings[i] = Finding(CHECK_ID, old.severity, own["message"])
