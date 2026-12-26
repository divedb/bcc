# Coding Style

## Documentation comments

Public API documentation uses `///` line comments with Doxygen commands
prefixed by a backslash (`\brief`, `\param`, `\return`, ...), in the style of
Rust doc comments — one `///` per line, never `/** ... */` blocks.

### Rules

- Every public class, function, method, and non-trivial enum/constant in a
  header carries a doc comment starting with `\brief`.
- Skip the doc comment when the declaration is self-evident: trivial
  accessors (`Begin()`, `End()`, `AtEnd()`), predicates that merely restate
  their name (`IsEOF()`, `IsValid()`), and fields or constants whose name
  already says what they hold. Document behavior and contracts, not the
  obvious — a `/// \brief` that just repeats the identifier is noise.
- Write the `\brief` as an imperative or descriptive sentence fragment that
  completes "This function/class ...". Keep it to one line when possible;
  continuation lines align under the first text column.
- Document every parameter with `\param <name>` and every non-void return
  value with `\return`. Align the descriptions of consecutive `\param`s.
- Refer to parameters and code identifiers inside prose with `\p` (e.g.
  "when `\p loc` is invalid" → `when \p loc is invalid`).
- Put preconditions, contracts, and lifetime notes after the `\param`/`\return`
  block or in a paragraph between `\brief` and them.
- Use `\note`, `\warning`, `\see` for callouts.
- Plain `//` comments are for implementation notes inside function bodies and
  other non-API remarks — never document an API with `//`.

### Example

```cpp
/// \brief Removes translation-phase backslash-newline splices in a single
///        pass.
///
/// \param raw The raw source text, possibly containing splices.
/// \return    A copy of \p raw with every splice removed.
inline std::string RemoveLineSplices(std::string_view raw);
```

```cpp
/// \brief The interned identifier information for this token, or nullptr.
///
/// Set by the preprocessor (see Preprocessor::ResolveIdentifier) for
/// identifier and keyword tokens; nullptr for all other tokens and for any
/// identifier that has not yet been looked up.
///
/// \return The interned identifier information for this token, or nullptr.
IdentifierInfo* GetIdentifierInfo() const noexcept;
```

### Doxygen commands in use

| Command   | Purpose                                   |
|-----------|-------------------------------------------|
| `\brief`  | One-line summary (required)               |
| `\param`  | Parameter description                     |
| `\return` | Return-value description                  |
| `\p`      | Inline reference to a parameter/identifier|
| `\note`   | Non-obvious behavioral note               |
| `\warning`| Hazard or precondition that can be missed |
| `\see`    | Cross-reference to related code           |

## Statement spacing

Blank lines separate logical steps inside a function body:

- After a control-flow block (`if`/`else`, `while`, `for`) or an `assert`
  group, insert one blank line before the next statement. `else`/`else if`
  still attach to their `if`. Consecutive single-line guard clauses that
  form one step may stay adjacent.
- A `return` preceded by other statements is separated from them by one
  blank line; a lone `return` needs none.

```cpp
inline std::size_t LineSpliceLength(const char* p, const char* end) noexcept {
  if (p == end || *p != '\\') return 0;

  const char* start = p++;

  while (p != end && (*p == ' ' || *p == '\t')) ++p;

  if (p == end || !IsNewLine(*p)) return 0;
  if (*p++ == '\r' && p != end && *p == '\n') ++p;

  return static_cast<std::size_t>(p - start);
}
```
