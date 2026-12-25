"""Order SDDP backward-pass apertures wettest → driest.

gtopt's ``sddp_options.num_apertures = N`` keeps N entries of each
phase's wetness order (``aperture_selection_mode``: ``strata`` by
default, ``head`` = the first N of ``Phase.apertures``).  gtopt ranks
the list itself (``aperture_order = auto``), but a list written
**wettest → driest** per phase keeps ``aperture_order = given`` and the
``head`` / ``stride`` picks meaningful.  The
``per_scene`` aperture chunk mode also relies on the same order for its
warm-start reuse.  Every converter that writes ``Phase.apertures``
(``plp2gtopt``, ``sddp2gtopt``) sorts with the helpers below, so the
ordering rule (descending wetness, ascending uid on ties) lives in one
place.

The wetness measure is the converter's choice (``plp2gtopt``: water
``flow × duration``; ``sddp2gtopt``: inflow energy); only the ranking
matters.

Since the 1.4 aperture-infeasibility fix the order is also the
**precondition of the SDDP wet transfer**
(``next_wetter_feasible_aperture_target``,
``include/gtopt/sddp_aperture.hpp``): gtopt reads an aperture's wetness
rank straight from its position in ``Phase.apertures`` and moves a failed
aperture's probability mass to the nearest feasible aperture *above* it
in this list (the nearest wetter one).  The transfer stays a valid
under-estimator only under this ordering — keep every writer of
``Phase.apertures`` sorted with these helpers.
"""

from collections.abc import Callable, Iterable, Mapping


def wetness_sort_key(
    wetness: Mapping[int, float],
) -> Callable[[int], tuple[float, int]]:
    """Return a sort key over aperture UIDs: wettest first, then uid asc.

    The key is ``(-wetness, uid)``, so ``sorted(...)`` yields apertures
    **wettest → driest** with a deterministic uid-ascending tiebreak.
    UIDs missing from ``wetness`` count as zero.
    """

    def key(uid: int) -> tuple[float, int]:
        return (-wetness.get(uid, 0.0), uid)

    return key


def order_wettest_first(
    uids: Iterable[int],
    wetness: Mapping[int, float],
) -> list[int]:
    """Sort aperture ``uids`` wettest → driest (ties: ascending uid).

    The sort is stable, so repeated UIDs stay adjacent.  With an empty
    ``wetness`` the result is plain ascending uid order.
    """
    return sorted(uids, key=wetness_sort_key(wetness))
