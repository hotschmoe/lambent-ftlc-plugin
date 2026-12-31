// Negative test: FTLC must map inline literal parse error directly to line 6, col 17.
#include <cstdint>

constexpr auto k_bad_parse = lambent`
  fn broken_inline(x: i64) -> i64 {
    let y = x + ;
    y
  }
`;

int main() {
    return static_cast<int>(k_bad_parse.broken_inline(1));
}
