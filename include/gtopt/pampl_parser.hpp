/**
 * @file      pampl_parser.hpp
 * @brief     Parser for pseudo-AMPL (.pampl) user constraint files
 * @date      Thu Mar 12 00:00:00 2026
 * @author    Marcelo Matus
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 *
 * This module provides `PamplParser::parse_file()`, which reads a `.pampl`
 * file and converts it to a vector of `UserConstraint` objects ready to be
 * merged into a `System::user_constraint_array`.
 *
 * ### PAMPL file format
 *
 * A `.pampl` file contains a sequence of constraint definitions, each
 * terminated by a semicolon.  Blank lines and `#` / `//` comments are
 * ignored everywhere.
 *
 * **Formal grammar (pseudo-BNF):**
 *
 * ```text
 * pampl_file      := [module_stmt]
 *                    (constraint_stmt | param_stmt | set_stmt | var_stmt
 *                     | table_stmt | read_stmt)*
 *
 * module_stmt     := 'module' IDENT ';'
 *                    # first statement only: the file's params are stored
 *                    # as `IDENT.<param>` (UserParam::module) and its
 *                    # constraints resolve bare names there first
 *                    # (UserConstraint::module).  ampl_options.hpp.
 *
 * set_stmt        := 'set' IDENT 'within' 'stage' ':=' (UID [','])* ';'
 *                    # AMPL-style set of stage uids (UID := non-negative
 *                    # integer).
 *                  | 'set' IDENT [':=' (NUMBER [','])*] ';'
 *                    # numeric set (OperatingMap axis grid); without data
 *                    # it is filled by a later table statement.
 *
 * mdparam_stmt    := 'param' IDENT '{' NSET (',' NSET)* '}'
 *                    ( ';'                                # filled by a table
 *                    | ':=' (NUMBER{n} (NUMBER | '.'))* ';'      # list form
 *                    | ':' NUMBER+ ':=' (NUMBER (NUMBER | '.')+)* ';' )
 *                    # n-D param over numeric sets (table form: 2-D);
 *                    # '.' is a missing entry (absent, never zero).
 *
 * table_stmt      := 'table' IDENT 'IN' [STRING] STRING ':'
 *                    '[' IDENT (',' IDENT)* ']' (',' IDENT ['~' IDENT])* ';'
 *                    # AMPL table read through Arrow (CSV / Parquet by
 *                    # extension, relative to the .pampl file): key
 *                    # columns fill the numeric sets, value columns the
 *                    # params (`p ~ col` reads column col).
 *
 * read_stmt       := 'read' 'table' IDENT ';'     # optional, no-op
 *
 * param_stmt      := 'param' IDENT '=' VALUE_EXPR ';'
 *                  | 'param' IDENT option_attr* 'default' VALUE_EXPR
 *                    option_attr* ';'
 *                    # run-time option `ampl.<module>.IDENT` (needs a
 *                    # module_stmt); attributes in any order, commas
 *                    # optional:
 *                    # option_attr := '>=' VALUE_EXPR | '<=' VALUE_EXPR
 *                    #              | 'binary' | 'integer' | STRING (doc)
 *                  | 'param' IDENT '[' 'month' ']' '=' '[' VALUE_EXPR
 *                    (',' VALUE_EXPR)* ']' ';'
 *                  | 'param' IDENT '{' SET_IDENT '}' ['default' VALUE_EXPR]
 *                    ':=' (UID NUMBER [','])* ';'
 *                    # stage-indexed param (AMPL data syntax): every UID
 *                    # must be a member of SET_IDENT and appear once;
 *                    # stages without an entry take the default (none →
 *                    # error when a constraint reads that stage).
 *
 * constraint_stmt := constraint_hdr? constraint_expr ';'
 *
 * constraint_hdr  := ['inactive'] 'constraint' IDENT [STRING]
 *                    (penalty_clause | rhs_clause | scope_clause)* ':'
 *
 * scope_clause    := 'scope' ('block' | 'stage' | 'phase' | 'global')
 *
 * penalty_clause  := 'penalty' VALUE_EXPR
 *
 * rhs_clause      := 'rhs' value_list
 *                    # per-block (scheduled) RHS → UserConstraint.rhs as the
 *                    # single-row TB matrix [[v0, ..., vK]] (one stage; a
 *                    # single value is a scalar broadcast); the inline
 *                    # `<op> NUMBER` tail of constraint_expr is the per-block
 *                    # fallback.
 *                  | 'rhs' '[' value_list (',' value_list)* ']'
 *                    # multi-stage RHS: one row per stage, one value per
 *                    # block of that stage → the JSON TB matrix verbatim.
 *                  | 'rhs' STRING
 *                    # field reference (FileSched), as the JSON string
 *                    # form "rhs": "field".
 *
 * value_list      := '[' VALUE_EXPR (',' VALUE_EXPR)* ']'
 *
 * let_stmt        := 'let' CLASS '(' (STRING | UID) ')' '.' IDENT
 *                    ':=' VALUE_EXPR ';'
 *                    # changes one field of an element in every stage and
 *                    # block (element_let.hpp has the fields)
 *
 * var_stmt        := 'var' var_decl (',' var_decl)* ';'
 * var_decl        := IDENT (var_attr [','])*
 * var_attr        := '>=' VALUE_EXPR | '<=' VALUE_EXPR | 'binary'
 *                  | 'integer' | 'scope' SCOPE | STRING (doc)
 *                    # With attributes: an LP column (DecisionVariable);
 *                    # constraints of the file use the bare name.  No
 *                    # `>=` means a lower bound of 0.
 *                    # Without attributes: no column, the name only labels
 *                    # a slack.  Every such name is captured in
 *                    # PamplParseResult.declared_vars; by naming convention
 *                    # ``var slack_<NAME>;`` also populates
 *                    # ``UserConstraint::slack_name`` on the matching
 *                    # constraint, so a soft constraint's auto-created
 *                    # slack column gets a user-controlled LP-internal
 *                    # label (CPLEX logs, .lp dumps).
 *
 * constraint_expr := <same syntax as UserConstraint::expression>
 *                    e.g. generator('G1').generation + ... <= 300,
 *                         for(stage in {1,2})
 *
 * STRING          := '"' ... '"'  |  '\'' ... '\''
 * IDENT           := [A-Za-z_][A-Za-z0-9_]*
 * ```
 *
 * ### Examples
 *
 * ```pampl
 * # System peak capacity limit
 * constraint gen_pair_limit "Combined generation limit for G1 and G2":
 *   generator('G1').generation + generator('G2').generation <= 300,
 *   for(stage in {1,2,3}, block in 1..24);
 *
 * # Inactive during tuning
 * inactive constraint flow_check:
 *   line('L1').flow <= 200;
 *
 * # No header — uid is auto-assigned
 * sum(generator(all).generation) <= 1000;
 *
 * # Per-block (scheduled) RHS: the inline `<= 0` is the fallback, the
 * # `rhs [...]` vector overrides it per block (one value per block).
 * constraint ralco_ramp_max "RALCO daily ramp" rhs [40, 40, 60, 60]:
 *   generator('RALCO').generation <= 0;
 *
 * # Two daily stages of 3 blocks: one rhs row per stage.
 * constraint ralco_cap rhs [[40, 40, 60], [50, 50, 70]]:
 *   generator('RALCO').generation <= 0;
 * ```
 *
 * ### Untrusted input
 *
 * PAMPL files may come from third parties.  Every resource a file can
 * make the parser consume is bounded by PamplLimits
 * (`options.sanity_options.pampl_limits`, defaults ON): file size,
 * statements, expression tokens, nesting depth, identifier / string
 * length, expansion of sets and lists, value magnitude.  With the limits
 * enabled the expression of every active constraint is also parsed
 * here, so its errors carry the file location.  Every error is a
 * PamplParseError with `origin:line:column`.  A `;` ends a statement only
 * outside comments and quoted strings; `[...]` value lists need their
 * commas; a UTF-8 byte-order mark is skipped.
 *
 * ### UID assignment
 *
 * If the file is merged into a system that already has constraints with UIDs
 * 1–N, pass `start_uid = N + 1` so there are no collisions.  When no header
 * is present the name is auto-generated as `"uc_<uid>"`.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include <gtopt/ampl_options.hpp>
#include <gtopt/decision_variable.hpp>
#include <gtopt/element_let.hpp>
#include <gtopt/pampl_limits.hpp>
#include <gtopt/resource_limits.hpp>
#include <gtopt/user_constraint.hpp>
#include <gtopt/user_param.hpp>
#include <gtopt/user_table.hpp>

namespace gtopt
{

/**
 * @brief Result of parsing a PAMPL file or string.
 *
 * Contains both parsed user constraints and parameter declarations.
 *
 * ``declared_vars`` carries any top-level ``var <ident>;`` declarations
 * the file contains.  PAMPL recognises them as AMPL-style free variable
 * declarations; each name is also matched against the parsed
 * constraints by naming convention: ``var slack_<NAME>;`` populates
 * ``UserConstraint::slack_name`` on the matching constraint, so the
 * declaration travels through to the LP-side slack column label
 * without the caller needing a separate slack-name CLI.
 */
/**
 * @brief A PAMPL `set NAME within stage := uid ... ;` declaration.
 *
 * Sets index stage-indexed params (`param p{NAME} := uid value ...;`);
 * the param itself carries its keys, so the set is kept for audit /
 * dump consumers only.
 */
struct PamplSet
{
  std::string name {};
  std::string within {};  ///< Index axis of the elements (only "stage")
  std::vector<Uid> elements {};  ///< Stage uids, declaration order
};

struct PamplParseResult
{
  std::vector<UserConstraint> constraints {};
  std::vector<UserParam> params {};
  std::vector<std::string> declared_vars {};
  /// `var` declarations with attributes (`var x binary;`): real LP
  /// columns.  The uids are unset; the loader assigns them.
  std::vector<DecisionVariable> decision_vars {};
  /// `let class('id').field := value;` statements, file order.
  std::vector<ElementLet> lets {};
  std::vector<PamplSet> sets {};
  /// Numeric sets (`set S := 22 24.21;`, or filled by a `table`).
  std::vector<UserSet> user_sets {};
  /// Multi-dimensional params over numeric sets (`param p{S1, S2}`,
  /// list / table form or AMPL `table ... IN`): OperatingMap data.
  std::vector<UserTable> user_tables {};
};

/**
 * @brief A PAMPL syntax, limit or validation error with its source
 *        location.
 *
 * `what()` reads `PAMPL error at <origin>:<line>:<column>: <message>`
 * (1-based line and column, column counted in bytes); the parts are
 * exposed for programmatic use.  Derives from `std::invalid_argument`,
 * like every other parse error of the PAMPL front end.
 */
class PamplParseError : public std::invalid_argument
{
public:
  PamplParseError(const std::string& formatted,
                  std::string message,
                  std::size_t line,
                  std::size_t column)
      : std::invalid_argument(formatted)
      , m_message_(std::move(message))
      , m_line_(line)
      , m_column_(column)
  {
  }

  [[nodiscard]] const std::string& message() const noexcept
  {
    return m_message_;
  }
  [[nodiscard]] std::size_t line() const noexcept { return m_line_; }
  [[nodiscard]] std::size_t column() const noexcept { return m_column_; }

private:
  std::string m_message_;
  std::size_t m_line_ {0};
  std::size_t m_column_ {0};
};

/**
 * @brief Parser for pseudo-AMPL constraint files (.pampl)
 *
 * Reads a `.pampl` text file (or string) and produces a list of
 * `UserConstraint` and `UserParam` objects.  Call `parse_file()` to parse
 * from a filesystem path, or `parse()` to parse from an in-memory string.
 *
 * ### Parameter declarations
 *
 * ```pampl
 * # Scalar parameter
 * param pct_elec = 35;
 *
 * # Monthly-indexed parameter (12 values, jan..dec)
 * param irr_seasonal[month] = [0, 0, 0, 100, 100, 100, 100, 100, 100, 100,
 *                               0, 0];
 *
 * # Stage-indexed parameter over a set of stage uids
 * set FORCED within stage := 2 5;
 * param forced_flow{FORCED} default 0 := 2 40.0 5 35.5;
 * ```
 *
 * Parameters can then be referenced by name in constraint expressions:
 *
 * ```pampl
 * constraint elec_limit:
 *   generator('G1').generation <= pct_elec;
 * ```
 */
class PamplParser
{
public:
  /**
   * @brief Parse a `.pampl` file into constraints and parameters.
   *
   * @param filepath   Path to the `.pampl` file.
   * @param start_uid  First UID to assign (default 1); increment by 1 for
   *                   each constraint so UIDs are unique.
   * @param limits    Input limits and validation switches (PamplLimits).
   * @param ampl      Global run-time option values (`options.ampl` +
   *                  `--set ampl.*`): substituted for the defaults of the
   *                  file module's option params before any fold.  Null:
   *                  the defaults.
   * @param max_table_bytes  Cap on the decompressed size of a compressed
   *                  `table ... IN` file (`resource_limits`; nullopt =
   *                  unlimited).
   * @return Parsed constraints and parameters.
   * @throws std::runtime_error  if the file cannot be opened.
   * @throws PamplParseError  on syntax errors and limit violations, with
   *         `<file>:<line>:<column>`.
   */
  [[nodiscard]] static PamplParseResult parse_file(
      std::string_view filepath,
      Uid start_uid = Uid {1},
      const PamplLimits& limits = {},
      const AmplOptionMap* ampl = nullptr,
      std::optional<std::uint64_t> max_table_bytes =
          ResourceLimits {}.input_file_cap());

  /**
   * @brief Parse a `.pampl` string into constraints and parameters.
   *
   * @param source    The PAMPL source text.
   * @param start_uid First UID to assign (default 1).
   * @param limits    Input limits and validation switches (PamplLimits).
   * @param origin    Name of the source in diagnostics (a file path).
   * @param ampl      Global run-time option values (see parse_file).
   * @param max_table_bytes  Cap of the table files (see parse_file).
   * @return Parsed constraints and parameters.
   * @throws PamplParseError  on syntax errors and limit violations.
   */
  [[nodiscard]] static PamplParseResult parse(
      std::string_view source,
      Uid start_uid = Uid {1},
      const PamplLimits& limits = {},
      std::string_view origin = "<pampl>",
      const AmplOptionMap* ampl = nullptr,
      std::optional<std::uint64_t> max_table_bytes =
          ResourceLimits {}.input_file_cap());
};

}  // namespace gtopt
