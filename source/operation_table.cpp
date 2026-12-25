// SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
/**
 * @file      operation_table.cpp
 * @brief     Expression compiler and evaluator of the operation tables
 * @date      Wed Dec 23 2026
 * @author    marcelo
 * @copyright Copyright (c) 2024-2026 Marcelo Matus. Dual-licensed,
 *            see LICENSING.md
 */

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <format>
#include <set>
#include <stdexcept>

#include <gtopt/operation_table.hpp>

namespace gtopt
{

namespace
{

constexpr std::array<std::string_view, 5> operation_builtins {
    "month",
    "first_stage",
    "month_start",
    "hours",
    "prev_hours",
};

[[nodiscard]] constexpr bool op_is_digit(char c) noexcept
{
  return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr bool op_is_name_start(char c) noexcept
{
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

[[nodiscard]] constexpr bool op_is_name_char(char c) noexcept
{
  return op_is_name_start(c) || op_is_digit(c);
}

[[nodiscard]] constexpr double op_flag(bool value) noexcept
{
  return value ? 1.0 : 0.0;
}

[[nodiscard]] std::optional<double> op_find(const OperationValues& values,
                                            std::string_view key)
{
  const auto it = values.find(key);
  return it == values.end() ? std::nullopt : std::optional {it->second};
}

}  // namespace

/// Recursive-descent parser of `OperationExpr`.
class OperationExprParser
{
public:
  using Op = OperationExpr::Op;
  using Result = std::expected<std::size_t, std::string>;

  explicit OperationExprParser(std::string_view text)
      : m_text_(text)
  {
  }

  [[nodiscard]] std::expected<OperationExpr, std::string> run()
  {
    const auto root = parse_or();
    if (!root) {
      return std::unexpected {root.error()};
    }
    skip_space();
    if (m_pos_ != m_text_.size()) {
      return std::unexpected {error("unexpected text")};
    }
    m_expr_.m_root_ = *root;
    return std::move(m_expr_);
  }

private:
  [[nodiscard]] std::string error(std::string_view what) const
  {
    return std::format("{} at position {} of '{}'", what, m_pos_ + 1, m_text_);
  }

  void skip_space() noexcept
  {
    while (m_pos_ < m_text_.size()
           && (m_text_[m_pos_] == ' ' || m_text_[m_pos_] == '\t'))
    {
      ++m_pos_;
    }
  }

  [[nodiscard]] bool accept(std::string_view symbol)
  {
    skip_space();
    if (!m_text_.substr(m_pos_).starts_with(symbol)) {
      return false;
    }
    m_pos_ += symbol.size();
    return true;
  }

  [[nodiscard]] bool accept_word(std::string_view word)
  {
    skip_space();
    const auto rest = m_text_.substr(m_pos_);
    if (!rest.starts_with(word)
        || (rest.size() > word.size() && op_is_name_char(rest[word.size()])))
    {
      return false;
    }
    m_pos_ += word.size();
    return true;
  }

  std::size_t add_node(Op op, std::vector<std::size_t> args)
  {
    m_expr_.m_nodes_.push_back({
        .op = op,
        .args = std::move(args),
    });
    return m_expr_.m_nodes_.size() - 1;
  }

  [[nodiscard]] Result parse_or()
  {
    if (m_depth_ >= OperationExpr::max_depth) {
      return std::unexpected {error("expression nested too deeply")};
    }
    ++m_depth_;
    auto left = parse_and();
    while (left && accept_word("or")) {
      left = combine(Op::logical_or, *left, parse_and());
    }
    --m_depth_;
    return left;
  }

  [[nodiscard]] Result parse_and()
  {
    auto left = parse_not();
    while (left && accept_word("and")) {
      left = combine(Op::logical_and, *left, parse_not());
    }
    return left;
  }

  [[nodiscard]] Result parse_not()
  {
    std::size_t count = 0;
    while (accept_word("not")) {
      ++count;
    }
    auto operand = parse_comparison();
    for (; operand && count > 0; --count) {
      operand = add_node(Op::logical_not, {*operand});
    }
    return operand;
  }

  [[nodiscard]] std::optional<Op> accept_comparison()
  {
    // Two-character symbols first.
    static constexpr std::array<std::pair<std::string_view, Op>, 6> symbols {{
        {"<=", Op::less_equal},
        {">=", Op::greater_equal},
        {"==", Op::equal},
        {"!=", Op::not_equal},
        {"<", Op::less},
        {">", Op::greater},
    }};
    for (const auto& [symbol, op] : symbols) {
      if (accept(symbol)) {
        return op;
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] Result parse_comparison()
  {
    auto left = parse_sum();
    if (!left) {
      return left;
    }
    if (const auto op = accept_comparison()) {
      left = combine(*op, *left, parse_sum());
      if (left && accept_comparison()) {
        return std::unexpected {error("chained comparison")};
      }
    }
    return left;
  }

  [[nodiscard]] Result parse_sum()
  {
    auto left = parse_product();
    while (left) {
      if (accept("+")) {
        left = combine(Op::add, *left, parse_product());
      } else if (accept("-")) {
        left = combine(Op::subtract, *left, parse_product());
      } else {
        break;
      }
    }
    return left;
  }

  [[nodiscard]] Result parse_product()
  {
    auto left = parse_unary();
    while (left) {
      if (accept("*")) {
        left = combine(Op::multiply, *left, parse_unary());
      } else if (accept("/")) {
        left = combine(Op::divide, *left, parse_unary());
      } else {
        break;
      }
    }
    return left;
  }

  [[nodiscard]] Result parse_unary()
  {
    std::size_t count = 0;
    while (accept("-")) {
      ++count;
    }
    auto operand = parse_primary();
    if (operand && count % 2 == 1) {
      operand = add_node(Op::negate, {*operand});
    }
    return operand;
  }

  [[nodiscard]] Result parse_primary()
  {
    if (accept("(")) {
      auto inner = parse_or();
      if (inner && !accept(")")) {
        return std::unexpected {error("expected ')'")};
      }
      return inner;
    }
    skip_space();
    if (m_pos_ >= m_text_.size()) {
      return std::unexpected {error("expected a value")};
    }
    const char c = m_text_[m_pos_];
    if (op_is_digit(c) || c == '.') {
      return parse_number();
    }
    if (op_is_name_start(c)) {
      return parse_name();
    }
    return std::unexpected {error("expected a value")};
  }

  [[nodiscard]] Result parse_number()
  {
    double value = 0.0;
    const auto rest = m_text_.substr(m_pos_);
    const auto [end, ec] =
        std::from_chars(rest.data(), rest.data() + rest.size(), value);
    if (ec != std::errc {}) {
      return std::unexpected {error("bad number")};
    }
    m_pos_ += static_cast<std::size_t>(end - rest.data());
    if (m_pos_ < m_text_.size() && op_is_name_start(m_text_[m_pos_])) {
      return std::unexpected {error("bad number")};
    }
    m_expr_.m_nodes_.push_back({
        .op = Op::number,
        .number = value,
    });
    return m_expr_.m_nodes_.size() - 1;
  }

  [[nodiscard]] std::string_view take_identifier() noexcept
  {
    const auto start = m_pos_;
    while (m_pos_ < m_text_.size() && op_is_name_char(m_text_[m_pos_])) {
      ++m_pos_;
    }
    return m_text_.substr(start, m_pos_ - start);
  }

  [[nodiscard]] Result parse_name()
  {
    std::string name {take_identifier()};
    if (name == "and" || name == "or" || name == "not") {
      return std::unexpected {error("expected a value")};
    }
    if (accept("(")) {
      return parse_call(name);
    }
    if (m_pos_ + 1 < m_text_.size() && m_text_[m_pos_] == '.'
        && op_is_name_start(m_text_[m_pos_ + 1]))
    {
      ++m_pos_;
      name += '.';
      name += take_identifier();
    }
    m_expr_.m_nodes_.push_back({
        .op = Op::name,
        .name = std::move(name),
    });
    return m_expr_.m_nodes_.size() - 1;
  }

  [[nodiscard]] Result parse_call(std::string_view function)
  {
    std::vector<std::size_t> args;
    bool more = !accept(")");
    while (more) {
      const auto arg = parse_or();
      if (!arg) {
        return arg;
      }
      args.push_back(*arg);
      more = accept(",");
      if (!more && !accept(")")) {
        return std::unexpected {error("expected ')'")};
      }
    }
    const auto count = args.size();
    if (function == "min" && count > 0) {
      return add_node(Op::minimum, std::move(args));
    }
    if (function == "max" && count > 0) {
      return add_node(Op::maximum, std::move(args));
    }
    if (function == "abs" && count == 1) {
      return add_node(Op::absolute, std::move(args));
    }
    if (function == "clamp" && count == 3) {
      return add_node(Op::clamp, std::move(args));
    }
    if (function == "if" && count == 3) {
      return add_node(Op::conditional, std::move(args));
    }
    return std::unexpected {error(std::format(
        "unknown function or wrong arity: {}/{}", function, count))};
  }

  [[nodiscard]] Result combine(Op op, std::size_t left, const Result& right)
  {
    if (!right) {
      return right;
    }
    return add_node(op, {left, *right});
  }

  std::string_view m_text_;
  std::size_t m_pos_ {0};
  int m_depth_ {0};
  OperationExpr m_expr_ {};
};

std::expected<OperationExpr, std::string> OperationExpr::parse(
    std::string_view text)
{
  return OperationExprParser {text}.run();
}

std::vector<std::string_view> OperationExpr::names() const
{
  std::vector<std::string_view> out;
  for (const auto& node : m_nodes_) {
    if (node.op == Op::name) {
      out.emplace_back(node.name);
    }
  }
  return out;
}

std::expected<double, std::string> OperationExpr::evaluate(
    const Lookup& lookup) const
{
  if (m_nodes_.empty()) {
    return std::unexpected {std::string {"empty expression"}};
  }
  auto value = eval_node(m_root_, lookup);
  if (value && !std::isfinite(*value)) {
    return std::unexpected {std::string {"non-finite value"}};
  }
  return value;
}

std::expected<double, std::string> OperationExpr::eval_node(
    std::size_t index, const Lookup& lookup) const
{
  const auto& node = m_nodes_[index];
  if (node.op == Op::number) {
    return node.number;
  }
  if (node.op == Op::name) {
    if (const auto value = lookup(node.name)) {
      return *value;
    }
    return std::unexpected {std::format("unknown name '{}'", node.name)};
  }

  const auto first = eval_node(node.args.front(), lookup);
  if (!first) {
    return first;
  }
  // Operators that do not evaluate every argument.
  if (node.op == Op::conditional) {
    return eval_node(*first != 0.0 ? node.args[1] : node.args[2], lookup);
  }
  if ((node.op == Op::logical_and && *first == 0.0)
      || (node.op == Op::logical_or && *first != 0.0))
  {
    return op_flag(node.op == Op::logical_or);
  }

  std::vector<double> v {*first};
  for (std::size_t i = 1; i < node.args.size(); ++i) {
    const auto arg = eval_node(node.args[i], lookup);
    if (!arg) {
      return arg;
    }
    v.push_back(*arg);
  }

  switch (node.op) {
    case Op::negate:
      return -v[0];
    case Op::logical_not:
      return op_flag(v[0] == 0.0);
    case Op::logical_and:
    case Op::logical_or:
      return op_flag(v[1] != 0.0);
    case Op::add:
      return v[0] + v[1];
    case Op::subtract:
      return v[0] - v[1];
    case Op::multiply:
      return v[0] * v[1];
    case Op::divide:
      if (v[1] == 0.0) {
        return std::unexpected {std::string {"division by zero"}};
      }
      return v[0] / v[1];
    case Op::less:
      return op_flag(v[0] < v[1]);
    case Op::less_equal:
      return op_flag(v[0] <= v[1]);
    case Op::greater:
      return op_flag(v[0] > v[1]);
    case Op::greater_equal:
      return op_flag(v[0] >= v[1]);
    case Op::equal:
      return op_flag(v[0] == v[1]);
    case Op::not_equal:
      return op_flag(v[0] != v[1]);
    case Op::minimum:
      return std::ranges::min(v);
    case Op::maximum:
      return std::ranges::max(v);
    case Op::absolute:
      return std::abs(v[0]);
    case Op::clamp:
      return std::min(std::max(v[0], v[1]), v[2]);
    case Op::number:
    case Op::name:
    case Op::conditional:
      break;
  }
  return std::unexpected {std::string {"bad expression node"}};
}

double operation_seepage(std::span<const OperationSeepageSegment> segments,
                         double volume) noexcept
{
  if (segments.empty()) {
    return 0.0;
  }
  const auto* active = &segments.front();
  for (const auto& segment : segments) {
    if (segment.volume <= volume) {
      active = &segment;
    }
  }
  return active->constant + (active->slope * volume);
}

OperationTableSet::OperationTableSet(std::vector<OperationTable> tables)
    : m_tables_(std::move(tables))
{
  // Names visible to every table: the stage data and the outputs so far.
  std::set<std::string, std::less<>> global(operation_builtins.begin(),
                                            operation_builtins.end());
  std::set<std::string, std::less<>> table_names;
  m_exprs_.reserve(m_tables_.size());

  for (const auto& table : m_tables_) {
    const auto fail = [&table](const std::string& what)
    {
      throw std::invalid_argument(
          std::format("operation_table '{}': {}", table.name, what));
    };
    if (table.name.empty() || !table_names.insert(table.name).second) {
      fail("empty or repeated table name");
    }

    std::set<std::string, std::less<>> local;
    const auto declare = [&](const std::string& name)
    {
      if (name.empty() || global.contains(name) || !local.insert(name).second) {
        fail(std::format("name '{}' is empty, reserved or repeated", name));
      }
    };
    for (const auto& [name, value] : table.params) {
      declare(name);
    }
    for (const auto& [name, values] : table.per_stage) {
      declare(name);
    }
    for (const auto& input : table.inputs) {
      declare(input.name);
      const auto sources = static_cast<int>(input.volume.has_value())
          + static_cast<int>(input.seepage.has_value())
          + static_cast<int>(!input.inflow.empty())
          + static_cast<int>(input.right_in.has_value())
          + static_cast<int>(input.prev_sol.has_value())
          + static_cast<int>(input.prev.has_value());
      if (sources != 1) {
        fail(std::format("input '{}' needs exactly one source, has {}",
                         input.name,
                         sources));
      }
      if (input.seepage.has_value() && input.segments.empty()) {
        fail(std::format("seepage input '{}' has no segments", input.name));
      }
      if (input.prev.has_value()
          && !std::ranges::contains(
              table.outputs, *input.prev, &OperationOutput::name))
      {
        fail(std::format("input '{}' reads the unknown output '{}'",
                         input.name,
                         *input.prev));
      }
      if (input.prev.has_value() && !input.initial.has_value()) {
        fail(std::format("input '{}' needs an initial value", input.name));
      }
    }

    auto& exprs = m_exprs_.emplace_back();
    for (const auto& output : table.outputs) {
      auto expr = OperationExpr::parse(output.expr);
      if (!expr) {
        fail(std::format("output '{}': {}", output.name, expr.error()));
      }
      for (const auto name : expr->names()) {
        if (!local.contains(name) && !global.contains(name)) {
          fail(
              std::format("output '{}': unknown name '{}'", output.name, name));
        }
      }
      declare(output.name);
      exprs.push_back(std::move(*expr));
    }
    for (const auto& output : table.outputs) {
      global.insert(std::format("{}.{}", table.name, output.name));
    }
  }
}

bool OperationTableSet::has_output(std::string_view key) const
{
  const auto dot = key.find('.');
  if (dot == std::string_view::npos) {
    return false;
  }
  const auto it =
      std::ranges::find(m_tables_, key.substr(0, dot), &OperationTable::name);
  return it != m_tables_.end()
      && std::ranges::contains(
             it->outputs, key.substr(dot + 1), &OperationOutput::name);
}

OperationValues OperationTableSet::evaluate(
    const OperationStage& stage,
    const ReadState& read_state,
    const OperationValues* previous) const
{
  const OperationValues builtins {
      {"month", stage.month},
      {"first_stage", op_flag(stage.first_stage)},
      {"month_start", op_flag(stage.month_start)},
      {"hours", stage.hours},
      {"prev_hours", stage.prev_hours},
  };

  OperationValues results;
  for (std::size_t t = 0; t < m_tables_.size(); ++t) {
    const auto& table = m_tables_[t];
    const auto fail = [&](std::string_view item, const std::string& what)
    {
      throw std::runtime_error(
          std::format("operation_table '{}', '{}', stage {}: {}",
                      table.name,
                      item,
                      stage.index + 1,
                      what));
    };

    OperationValues local(table.params.begin(), table.params.end());
    for (const auto& [name, values] : table.per_stage) {
      if (stage.index >= values.size()) {
        fail(name, std::format("only {} stage values", values.size()));
      }
      local.emplace(name, values[stage.index]);
    }
    for (const auto& input : table.inputs) {
      double value = 0.0;
      if (input.prev.has_value()) {
        if (previous == nullptr) {
          value = input.initial.value_or(0.0);
        } else if (const auto last =
                       op_find(*previous,
                               std::format("{}.{}", table.name, *input.prev)))
        {
          value = *last;
        } else {
          fail(input.name, "no value from the previous stage");
        }
      } else if (input.seepage.has_value()) {
        value = operation_seepage(input.segments,
                                  read_state({
                                      .name = input.name,
                                      .volume = input.seepage,
                                  }));
      } else {
        value = read_state(input);
      }
      if (!std::isfinite(value)) {
        fail(input.name, "non-finite input");
      }
      local.emplace(input.name, value);
    }

    const OperationExpr::Lookup lookup =
        [&](std::string_view name) -> std::optional<double>
    {
      if (const auto value = op_find(local, name)) {
        return value;
      }
      if (const auto value = op_find(results, name)) {
        return value;
      }
      return op_find(builtins, name);
    };
    for (std::size_t i = 0; i < table.outputs.size(); ++i) {
      const auto& output = table.outputs[i];
      const auto value = m_exprs_[t][i].evaluate(lookup);
      if (!value) {
        fail(output.name, value.error());
      }
      local.emplace(output.name, *value);
      results.emplace(std::format("{}.{}", table.name, output.name), *value);
    }
  }
  return results;
}

}  // namespace gtopt
