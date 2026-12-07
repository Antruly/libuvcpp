/**
 * @file src/db/uvcpp_db_raw.cpp
 * @brief `uvcpp_db_raw.h` 的实现：结果容器 + 构造器。
 * @author zhuweiye
 * @version 1.0.0
 *
 * 这里一行数据库客户端代码都没有 —— 后端只通过 `raw_builder` 把已经取到的
 * 字节/列信息交进来。两种存储形态的分工写在 `uvcpp_db_raw_internal.h`。
 */

#include "db/uvcpp_db_raw.h"

#include <uvcpp/uvcpp_config.h>

#if UVCPP_DB_ENABLE

#include <cstring>
#include <utility>

#include "db/uvcpp_db_raw_internal.h"

namespace uvcpp {

namespace {

const uvcpp_db_raw_value& null_value() {
  static const uvcpp_db_raw_value kNull = {uvcpp_db_bytes{nullptr, 0}, true,
                                           uvcpp_db_type::NIL, 0,
                                           uvcpp_db_raw_format::TEXT};
  return kNull;
}

}  // namespace

struct uvcpp_db_raw_result::impl {
  bool valid = false;
  size_t rows = 0;
  size_t columns = 0;

  std::vector<std::string> names;
  std::vector<uvcpp_db_type> column_types;
  std::vector<unsigned int> column_native_types;
  std::vector<uvcpp_db_raw_format> column_formats;

  /// 所有 owned 格子拼成的一块。`offsets[i]` 是第 i 格在里面的起点。
  std::vector<char> data;
  std::vector<size_t> offsets;
  std::vector<size_t> lengths;
  /// 1 = NULL；`offsets/lengths` 对 NULL 格无意义。
  std::vector<unsigned char> null_flags;
  /// 1 = 字节在 `data` 里；0 = 指进 `backend.result`。
  std::vector<unsigned char> owned;

  /// **逐格**的类型/后端类型/格式。SQLite 是动态类型，同一列不同行可以不同；
  /// 列的元信息只用来回答 `column_type()` 这类 schema 问题。
  std::vector<uvcpp_db_type> cell_types;
  std::vector<unsigned int> cell_native_types;
  std::vector<uvcpp_db_raw_format> cell_formats;

  db_detail::pg_raw_accessors backend;

  ~impl() {
    if (backend.result != nullptr && backend.clear != nullptr) {
      backend.clear(backend.result);
    }
    backend.result = nullptr;
  }
};

uvcpp_db_raw_result::uvcpp_db_raw_result() = default;
uvcpp_db_raw_result::~uvcpp_db_raw_result() = default;
uvcpp_db_raw_result::uvcpp_db_raw_result(const uvcpp_db_raw_result&) = default;
uvcpp_db_raw_result& uvcpp_db_raw_result::operator=(
    const uvcpp_db_raw_result&) = default;
uvcpp_db_raw_result::uvcpp_db_raw_result(uvcpp_db_raw_result&&) UVCPP_NOEXCEPT =
    default;
uvcpp_db_raw_result& uvcpp_db_raw_result::operator=(
    uvcpp_db_raw_result&&) UVCPP_NOEXCEPT = default;

bool uvcpp_db_raw_result::valid() const {
  return impl_ && impl_->valid;
}

size_t uvcpp_db_raw_result::row_count() const {
  return impl_ ? impl_->rows : 0;
}

size_t uvcpp_db_raw_result::column_count() const {
  return impl_ ? impl_->columns : 0;
}

const char* uvcpp_db_raw_result::column_name(size_t column) const {
  if (!impl_ || column >= impl_->columns) return "";
  return impl_->names[column].c_str();
}

uvcpp_db_type uvcpp_db_raw_result::column_type(size_t column) const {
  if (!impl_ || column >= impl_->columns) return uvcpp_db_type::NIL;
  return impl_->column_types[column];
}

unsigned int uvcpp_db_raw_result::column_native_type(size_t column) const {
  if (!impl_ || column >= impl_->columns) return 0;
  return impl_->column_native_types[column];
}

uvcpp_db_raw_value uvcpp_db_raw_result::value(size_t row,
                                              size_t column) const {
  if (!impl_ || row >= impl_->rows || column >= impl_->columns) {
    return null_value();
  }
  const size_t i = row * impl_->columns + column;
  if (impl_->cell_types.empty()) {
    // PostgreSQL 的整块结果：没有逐格登记，列元信息就是这一格的信息。
    uvcpp_db_raw_value out = {uvcpp_db_bytes{nullptr, 0}, true,
                              impl_->column_types[column],
                              impl_->column_native_types[column],
                              impl_->column_formats[column]};
    const db_detail::pg_raw_accessors& b = impl_->backend;
    if (b.result == nullptr || b.is_null == nullptr || b.value == nullptr ||
        b.length == nullptr) {
      return out;
    }
    const int r = static_cast<int>(row);
    const int c = static_cast<int>(column);
    out.is_null = b.is_null(b.result, r, c) != 0;
    if (!out.is_null) {
      out.bytes.data = b.value(b.result, r, c);
      const int len = b.length(b.result, r, c);
      out.bytes.size = len > 0 ? static_cast<size_t>(len) : 0;
    }
    return out;
  }
  if (i >= impl_->cell_types.size()) return null_value();

  uvcpp_db_raw_value out = {uvcpp_db_bytes{nullptr, 0}, true,
                            impl_->cell_types[i], impl_->cell_native_types[i],
                            impl_->cell_formats[i]};

  if (impl_->owned[i]) {
    out.is_null = impl_->null_flags[i] != 0;
    if (!out.is_null) {
      const size_t len = impl_->lengths[i];
      out.bytes.data = len == 0 ? "" : &impl_->data[impl_->offsets[i]];
      out.bytes.size = len;
    }
    return out;
  }

  // 后端直通：PGresult 归结果所有，所以指针在本副本存续期间有效。
  const db_detail::pg_raw_accessors& b = impl_->backend;
  if (b.result == nullptr || b.is_null == nullptr || b.value == nullptr ||
      b.length == nullptr) {
    return out;  // 没有后端对象 = NULL（构造器不会走到，防一手）
  }
  const int r = static_cast<int>(row);
  const int c = static_cast<int>(column);
  out.is_null = b.is_null(b.result, r, c) != 0;
  if (!out.is_null) {
    out.bytes.data = b.value(b.result, r, c);
    const int len = b.length(b.result, r, c);
    out.bytes.size = len > 0 ? static_cast<size_t>(len) : 0;
  }
  return out;
}

bool uvcpp_db_raw_result::is_null(size_t row, size_t column) const {
  if (!impl_ || row >= impl_->rows || column >= impl_->columns) return true;
  const size_t i = row * impl_->columns + column;
  if (impl_->null_flags.empty()) {
    const db_detail::pg_raw_accessors& b = impl_->backend;
    if (b.result == nullptr || b.is_null == nullptr) return true;
    return b.is_null(b.result, static_cast<int>(row),
                     static_cast<int>(column)) != 0;
  }
  if (i >= impl_->null_flags.size()) return true;
  if (impl_->owned[i]) return impl_->null_flags[i] != 0;
  const db_detail::pg_raw_accessors& b = impl_->backend;
  if (b.result == nullptr || b.is_null == nullptr) return true;
  return b.is_null(b.result, static_cast<int>(row), static_cast<int>(column)) !=
         0;
}

// ---------------------------------------------------------------------------
// raw_builder
// ---------------------------------------------------------------------------

namespace db_detail {

raw_builder::raw_builder() = default;

void raw_builder::reset(size_t columns) {
  std::shared_ptr<uvcpp_db_raw_result::impl> p(
      new uvcpp_db_raw_result::impl());
  p->valid = true;
  p->columns = columns;
  p->names.resize(columns);
  p->column_types.assign(columns, uvcpp_db_type::NIL);
  p->column_native_types.assign(columns, 0u);
  p->column_formats.assign(columns, uvcpp_db_raw_format::TEXT);
  p->cell_types.reserve(columns);
  p->cell_native_types.reserve(columns);
  p->cell_formats.reserve(columns);
  p->offsets.reserve(columns);
  p->lengths.reserve(columns);
  p->null_flags.reserve(columns);
  p->owned.reserve(columns);

  out_.impl_ = std::move(p);
  columns_ = columns;
  rows_ = 0;
  reset_done_ = true;
}

void raw_builder::set_column(size_t column, const std::string& name,
                             uvcpp_db_type type, unsigned int native_type,
                             uvcpp_db_raw_format format) {
  if (!reset_done_ || !out_.impl_ || column >= columns_) return;
  out_.impl_->names[column] = name;
  out_.impl_->column_types[column] = type;
  out_.impl_->column_native_types[column] = native_type;
  out_.impl_->column_formats[column] = format;
}

size_t raw_builder::add_row() {
  if (!reset_done_ || !out_.impl_) return static_cast<size_t>(-1);
  const size_t row = rows_;
  ++rows_;
  out_.impl_->rows = rows_;
  const size_t n = rows_ * columns_;
  out_.impl_->offsets.resize(n, 0);
  out_.impl_->lengths.resize(n, 0);
  out_.impl_->null_flags.resize(n, 1);
  // 默认按后端直通；owned 格子由 set_owned_cell 置 1。没设过的格子两边都
  // 表示"没有字节"，`value()` 会把它当 NULL 交出去，而不是读未初始化内存。
  out_.impl_->owned.resize(n, 0);
  out_.impl_->cell_types.resize(n, uvcpp_db_type::NIL);
  out_.impl_->cell_native_types.resize(n, 0u);
  out_.impl_->cell_formats.resize(n, uvcpp_db_raw_format::TEXT);
  return row;
}

void raw_builder::set_backend_rows(size_t rows) {
  if (!reset_done_ || !out_.impl_) return;
  out_.impl_->rows = rows;
  rows_ = rows;
}

void raw_builder::set_owned_cell(size_t row, size_t column, const char* data,
                                 size_t size, bool is_null, uvcpp_db_type type,
                                 unsigned int native_type,
                                 uvcpp_db_raw_format format) {
  if (!reset_done_ || !out_.impl_ || row >= rows_ || column >= columns_) {
    return;
  }
  uvcpp_db_raw_result::impl& p = *out_.impl_;
  const size_t i = row * columns_ + column;
  p.owned[i] = 1;
  p.null_flags[i] = is_null ? 1 : 0;
  p.cell_types[i] = is_null ? uvcpp_db_type::NIL : type;
  p.cell_native_types[i] = native_type;
  p.cell_formats[i] = format;
  if (is_null) {
    p.offsets[i] = p.data.size();
    p.lengths[i] = 0;
    return;
  }
  p.offsets[i] = p.data.size();
  p.lengths[i] = size;
  if (size != 0) {
    if (data == nullptr) {
      // `set_owned_cell` 的契约：非 NULL 时 `data` 必须有效。驱动侧不会
      // 传 nullptr + 非零长度；真发生了就按空串收，免得越界读。
      p.lengths[i] = 0;
      return;
    }
    p.data.insert(p.data.end(), data, data + size);
  }
}

void raw_builder::set_backend_cell(size_t row, size_t column,
                                   uvcpp_db_type type,
                                   unsigned int native_type,
                                   uvcpp_db_raw_format format) {
  if (!reset_done_ || !out_.impl_ || row >= rows_ || column >= columns_) {
    return;
  }
  uvcpp_db_raw_result::impl& p = *out_.impl_;
  const size_t i = row * columns_ + column;
  p.owned[i] = 0;
  p.cell_types[i] = type;
  p.cell_native_types[i] = native_type;
  p.cell_formats[i] = format;
}

void raw_builder::set_backend(const pg_raw_accessors& accessors) {
  if (!out_.impl_) return;
  // 同一个 builder 只该挂一个后端对象。重复挂说明调用方漏了 reset() ——
  // 前一个对象没人释放就是泄漏，所以这里先释放旧的再换。
  uvcpp_db_raw_result::impl& p = *out_.impl_;
  if (p.backend.result != nullptr && p.backend.clear != nullptr &&
      p.backend.result != accessors.result) {
    p.backend.clear(p.backend.result);
  }
  p.backend = accessors;
}

uvcpp_db_raw_result raw_builder::finish() {
  uvcpp_db_raw_result out = out_;
  out_ = uvcpp_db_raw_result();
  columns_ = 0;
  rows_ = 0;
  reset_done_ = false;
  return out;
}

uvcpp_db_raw_result raw_empty_result() {
  raw_builder b;
  b.reset(0);
  return b.finish();
}

}  // namespace db_detail
}  // namespace uvcpp

#endif  // UVCPP_DB_ENABLE
