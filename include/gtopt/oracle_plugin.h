/* SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial */
/**
 * @file      oracle_plugin.h
 * @brief     C operations table of a stability oracle plugin
 *            (`libgtopt_oracle_<name>.so`), ABI 2
 * @date      2026-12-08
 * @copyright Copyright (c) 2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * gtopt-stability docs/stability-env.md rev 2, section 6.  Plain C (C99
 * and C++): the plugin is built in another repository, at another pace,
 * and the boundary must survive a change of libstdc++ or of the C++
 * types on either side.  gtopt owns the header (the host defines the
 * ABI, as for the sparse LU and NLP tables); a plugin includes it.
 *
 * ABI 2 (audit 2026-12, P1): `gtopt_oracle_ops` gained a leading
 * `size_t struct_size` — the plugin sets it to `sizeof(gtopt_oracle_ops)`
 * of the headers IT was built with, and the host validates it against
 * the fields it is about to call (a table smaller than a field's end is
 * refused before that op is dereferenced).  A v1 table's first word was
 * its `abi`: read as `struct_size` it is a tiny number and fails the
 * same check, so an old plugin is always refused, never called through
 * garbage pointers.
 *
 * Rules of the boundary:
 *  - `extern "C" const gtopt_oracle_ops* gtopt_oracle_stability_v1(void)`
 *    returns a static, versioned table; no global state.
 *  - No entry point throws: every failure is a `gtopt_oracle_status` and,
 *    where the signature has one, a NUL-terminated message in the
 *    caller's `err` buffer (truncated to `err_len`).
 *  - Memory: the plugin never frees host memory nor hands out its own;
 *    the result and its gradient arrays are the caller's.
 *  - An env is used by one thread at a time; distinct envs run
 *    concurrently.
 *  - Call order: create -> [set_* ...] -> initialize -> solve (any
 *    number of times); a setter invalidates the point until the next
 *    initialize (`solve` then returns GTOPT_ORACLE_E_STATE); restore
 *    needs a snapshot.  `create` leaves the env initialised at the case's
 *    own point.
 *  - Every input count (`n`, `n_files`, `n_events`, `n_contingencies`,
 *    ...) is validated against `GTOPT_ORACLE_MAX_INPUT_ENTRIES` before
 *    the vectors are walked: `GTOPT_ORACLE_E_INPUT`, never OOM.
 *  - Units: powers in p.u. of the system base (`s_base` of the case),
 *    voltages in p.u., times in s; every margin in its criterion's unit.
 */
#ifndef GTOPT_ORACLE_PLUGIN_H
#define GTOPT_ORACLE_PLUGIN_H

#include <stddef.h>  // NOLINT(modernize-deprecated-headers): C header
#include <stdint.h>  // NOLINT(modernize-deprecated-headers): C header

#ifdef __cplusplus
extern "C"
{
#endif

/* NOLINTBEGIN(modernize-*,cppcoreguidelines-macro-usage,readability-identifier-naming)
 */

#define GTOPT_ORACLE_ABI 2

/** Upper bound every implementation must enforce on an input element
    count (`n`, `n_files`, `n_events`, `n_contingencies`, ...) BEFORE
    walking the caller's arrays: a corrupted or hostile case must fail
    with GTOPT_ORACLE_E_INPUT, never with an out-of-memory crash
    (audit 2026-12, P1 — the input vectors have no other size limit).
    Orders of magnitude above any realistic stability case. */
#define GTOPT_ORACLE_MAX_INPUT_ENTRIES ((size_t)10000000)

/** Status of every entry point: stable in the ABI. */
typedef enum gtopt_oracle_status
{
  GTOPT_ORACLE_OK = 0,
  GTOPT_ORACLE_E_ABI = 1, /**< table / options version mismatch */
  GTOPT_ORACLE_E_INPUT = 2, /**< unreadable or invalid case / argument */
  GTOPT_ORACLE_E_LOOKUP = 3, /**< unknown uid */
  GTOPT_ORACLE_E_INDEX = 4, /**< index out of range */
  GTOPT_ORACLE_E_LOAD_FLOW = 5, /**< the point cannot be repaired */
  GTOPT_ORACLE_E_INIT = 6, /**< device initialisation */
  GTOPT_ORACLE_E_SOLVE = 7, /**< the integrator does not advance */
  GTOPT_ORACLE_E_STATE = 8, /**< call out of order */
  GTOPT_ORACLE_E_MEMORY = 9, /**< allocation failure */
  GTOPT_ORACLE_E_INTERNAL = 10 /**< anything else (a bug) */
} gtopt_oracle_status;

/** What a uid names (`lookup`). */
typedef enum gtopt_oracle_kind
{
  GTOPT_ORACLE_BUS = 0,
  GTOPT_ORACLE_GENERATOR = 1,
  GTOPT_ORACLE_DEMAND = 2,
  GTOPT_ORACLE_BRANCH = 3
} gtopt_oracle_kind;

/** Event types of a contingency (`gtopt_oracle_event.type`). */
typedef enum gtopt_oracle_event_type
{
  GTOPT_ORACLE_EV_BUS_FAULT = 0, /**< uid = bus; r, x the fault [p.u.] */
  GTOPT_ORACLE_EV_CLEAR_FAULT = 1, /**< uid = bus */
  GTOPT_ORACLE_EV_LINE_TRIP = 2, /**< uid = branch */
  GTOPT_ORACLE_EV_LINE_CLOSE = 3, /**< uid = branch */
  GTOPT_ORACLE_EV_GENERATOR_TRIP = 4, /**< uid = generator */
  GTOPT_ORACLE_EV_GENERATION_REDUCE = 5, /**< uid = generator, fraction */
  GTOPT_ORACLE_EV_LOAD_SHED = 6, /**< uid = demand, fraction */
  GTOPT_ORACLE_EV_LOAD_RECONNECT = 7, /**< uid = demand, fraction */
  GTOPT_ORACLE_EV_LOAD_STEP = 8 /**< uid = bus; r, x the shunt [p.u.] */
} gtopt_oracle_event_type;

/** One event of a contingency. */
typedef struct gtopt_oracle_event
{
  int32_t type; /**< gtopt_oracle_event_type */
  double t; /**< [s] */
  int64_t uid; /**< the bus / branch / generator / demand */
  double fraction; /**< (0, 1]; 0 = the whole element */
  double r, x; /**< fault / step impedance [p.u.]; both 0 = bolted */
} gtopt_oracle_event;

/** A contingency: its events (times absolute, in s). */
typedef struct gtopt_oracle_contingency
{
  const gtopt_oracle_event* events;
  size_t n_events;
} gtopt_oracle_contingency;

/** `create` options; fill with gtopt_oracle_options_init. */
typedef struct gtopt_oracle_options
{
  uint32_t abi; /**< GTOPT_ORACLE_ABI of the caller */
  uint32_t struct_size; /**< sizeof(gtopt_oracle_options) */
  /** files[0 .. n_network_files) are network files, the rest dynamic
      files; each set is merged by uid (gtopt's merge_by_uid). */
  size_t n_network_files;
  /** a new point rebinds the built DAE (1, default) or rebuilds it (0);
      both give bit-identical results */
  int32_t rebind;
  /** load-flow start of every point: 0 reference (default, order
      independent), 1 cold, 2 previous point (order dependent) */
  int32_t load_flow_start;
  /** 1: the dynamic files' own events run in every contingency; 0
      (default): a contingency's events are the only ones */
  int32_t case_events;
} gtopt_oracle_options;

/** `solve` options; fill with gtopt_oracle_solve_options_init. */
typedef struct gtopt_oracle_solve_options
{
  uint32_t abi; /**< GTOPT_ORACLE_ABI of the caller */
  uint32_t struct_size; /**< sizeof(gtopt_oracle_solve_options) */
  double t_end; /**< [s] */
  int32_t solver; /**< 0 BDF (default), 1 trapezoidal, 2 Chebyshev */
  double rtol, atol; /**< integrator tolerances */
  /* criteria (thresholds of the margins) */
  double angle_spread_rad; /**< max delta_i - min delta_i [rad] */
  double nadir_hz; /**< [Hz]; <= 0: f_base - 1.2 */
  double rocof_hz_s; /**< [Hz/s] */
  double rocof_window_s; /**< [s] */
  double voltage_pu; /**< [p.u.] */
  double voltage_recovery_s; /**< voltage counted from last event + [s] */
  /* early stop: never changes the verdict nor the margins */
  int32_t early_stop; /**< 1 on (default), 0 off */
  double stop_angle_spread_rad; /**< loss of synchronism [rad] */
  double stop_frequency_band_hz; /**< [Hz] */
  double stop_damping_window_s; /**< [s] */
  /* critical clearing time: bisection on the clearing events of every
     contingency with a bus fault (the events at its clear_fault time) */
  int32_t cct; /**< 1 on, 0 off (default) */
  double cct_max_s; /**< longest fault duration searched [s] */
  double cct_tol_s; /**< bisection tolerance [s] */
  /* gradients by finite differences (set_gradient_generators) */
  int32_t gradients; /**< 1 on, 0 off (default) */
  double gradient_dp; /**< perturbation of p [p.u.] */
} gtopt_oracle_solve_options;

/** A signed margin: positive = met, negative = violated. */
typedef struct gtopt_oracle_margin
{
  double value; /**< in the criterion's unit */
  int32_t contingency; /**< index in the solve list; -1 if none */
  int64_t uid_a, uid_b; /**< machines / bus / island setting it */
  double t; /**< [s] */
} gtopt_oracle_margin;

typedef struct gtopt_oracle_result
{
  int32_t stable; /**< every margin >= 0 */
  gtopt_oracle_margin angle; /**< [rad] */
  gtopt_oracle_margin nadir; /**< [Hz] */
  gtopt_oracle_margin rocof; /**< [Hz/s] */
  gtopt_oracle_margin voltage; /**< [p.u.] */
  int32_t has_cct;
  gtopt_oracle_margin cct; /**< CCT - clearing time [s] */
  /** gradients: caller's arrays of length n_grad (NULL = not wanted),
      in the order of set_gradient_generators; d/dp in [margin unit /
      p.u.], d/dst = margin(out of service) - margin(in service) */
  size_t n_grad;
  double* d_angle_dp;
  double* d_nadir_dp;
  double* d_rocof_dp;
  double* d_voltage_dp;
  double* d_angle_dst;
  double* d_nadir_dst;
  double* d_rocof_dst;
  double* d_voltage_dst;
  double shed_mw, tripped_mw; /**< [MW] */
  int64_t steps, newton, factorizations;
  uint64_t numeric_bytes;
} gtopt_oracle_result;

typedef struct gtopt_oracle_ops
{
  /** `sizeof(gtopt_oracle_ops)` of the plugin's headers: the host
      refuses a table whose struct_size does not reach every op it is
      about to call (a v1 table reads here as its old `abi` — a tiny
      number — and is refused the same way).  Fields only ever APPEND
      to this struct, so `struct_size >= offsetof(field) + sizeof(field)`
      version-gates every op. */
  size_t struct_size;
  uint32_t abi; /**< GTOPT_ORACLE_ABI */
  const char* name; /**< "stability" */
  const char* (*version)(void);
  gtopt_oracle_status (*create)(const char* const* files,
                                size_t n_files,
                                const gtopt_oracle_options* opts,
                                void** env,
                                char* err,
                                size_t err_len);
  void (*destroy)(void* env);
  size_t (*workspace_bytes)(const void* env);
  gtopt_oracle_status (*lookup)(const void* env,
                                gtopt_oracle_kind kind,
                                int64_t uid,
                                int32_t* index);
  gtopt_oracle_status (*set_generators)(void* env,
                                        const int32_t* idx,
                                        const double* p,
                                        const double* q,
                                        const int32_t* in_service,
                                        size_t n);
  gtopt_oracle_status (*set_demands)(void* env,
                                     const int32_t* idx,
                                     const double* p,
                                     const double* q,
                                     const int32_t* in_service,
                                     size_t n);
  gtopt_oracle_status (*set_bus_voltages)(void* env,
                                          const int32_t* idx,
                                          const double* vr,
                                          const double* vi,
                                          size_t n);
  gtopt_oracle_status (*set_branch_status)(void* env,
                                           const int32_t* idx,
                                           const int32_t* in_service,
                                           size_t n);
  gtopt_oracle_status (*set_gradient_generators)(void* env,
                                                 const int32_t* idx,
                                                 size_t n);
  gtopt_oracle_status (*initialize)(void* env, char* err, size_t err_len);
  gtopt_oracle_status (*snapshot)(void* env);
  gtopt_oracle_status (*restore)(void* env);
  gtopt_oracle_status (*solve)(void* env,
                               const gtopt_oracle_contingency* list,
                               size_t n_contingencies,
                               const gtopt_oracle_solve_options* opts,
                               gtopt_oracle_result* out,
                               char* err,
                               size_t err_len);
} gtopt_oracle_ops;

/** The entry point of the stability plugin. */
typedef const gtopt_oracle_ops* (*gtopt_oracle_entry)(void);

/** The defaults of docs/stability-env.md section 1-3. */
static inline void gtopt_oracle_options_init(gtopt_oracle_options* o)
{
  o->abi = GTOPT_ORACLE_ABI;
  o->struct_size = (uint32_t)sizeof(gtopt_oracle_options);
  o->n_network_files = 1;
  o->rebind = 1;
  o->load_flow_start = 0;
  o->case_events = 0;
}

static inline void gtopt_oracle_solve_options_init(
    gtopt_oracle_solve_options* o)
{
  o->abi = GTOPT_ORACLE_ABI;
  o->struct_size = (uint32_t)sizeof(gtopt_oracle_solve_options);
  o->t_end = 10.0;
  o->solver = 0;
  o->rtol = 1e-4;
  o->atol = 1e-6;
  o->angle_spread_rad = 3.14159265358979323846;
  o->nadir_hz = 0.0;
  o->rocof_hz_s = 2.0;
  o->rocof_window_s = 0.1;
  o->voltage_pu = 0.8;
  o->voltage_recovery_s = 1.0;
  o->early_stop = 1;
  o->stop_angle_spread_rad = 3.14159265358979323846;
  o->stop_frequency_band_hz = 0.2;
  o->stop_damping_window_s = 2.0;
  o->cct = 0;
  o->cct_max_s = 1.0;
  o->cct_tol_s = 1e-3;
  o->gradients = 0;
  o->gradient_dp = 1e-3;
}

/* NOLINTEND(modernize-*,cppcoreguidelines-macro-usage,readability-identifier-naming)
 */

#ifdef __cplusplus
}
#endif

#endif /* GTOPT_ORACLE_PLUGIN_H */
