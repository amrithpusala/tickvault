// tickvault._native: .tvc files as Arrow record batches through the Arrow C Data Interface.
//
// Columns are handed to Arrow without a copy: each exported array points at a std::vector the
// decoder filled, and owns it (through a shared_ptr in the array's private data) until Arrow
// releases it. pyarrow imports the batches with the PyCapsule interface (__arrow_c_array__),
// so this module needs no Arrow C++ library.
//
// Only this boundary throws: FormatError (std::expected) becomes tickvault.TickVaultError.

#include "tv/core/event.hpp"
#include "tv/core/fixed.hpp"
#include "tv/format/file.hpp"
#include "tv/format/flat_book.hpp"
#include "tv/format/reconstruct.hpp"

#include <pybind11/pybind11.h>
#include <pybind11/stl.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace py = pybind11;

// The Arrow C Data Interface structs, verbatim from the specification (ABI-stable).
// https://arrow.apache.org/docs/format/CDataInterface.html
extern "C" {
// NOLINTBEGIN(modernize-avoid-c-arrays,cppcoreguidelines-avoid-c-arrays)
struct ArrowSchema {
  const char* format;
  const char* name;
  const char* metadata;
  int64_t flags;
  int64_t n_children;
  struct ArrowSchema** children;
  struct ArrowSchema* dictionary;
  void (*release)(struct ArrowSchema*);
  void* private_data;
};

struct ArrowArray {
  int64_t length;
  int64_t null_count;
  int64_t offset;
  int64_t n_buffers;
  int64_t n_children;
  const void** buffers;
  struct ArrowArray** children;
  struct ArrowArray* dictionary;
  void (*release)(struct ArrowArray*);
  void* private_data;
};
// NOLINTEND(modernize-avoid-c-arrays,cppcoreguidelines-avoid-c-arrays)
}

namespace {

struct TickVaultError : std::exception {
  explicit TickVaultError(std::string m) : msg(std::move(m)) {}
  [[nodiscard]] const char* what() const noexcept override { return msg.c_str(); }
  std::string msg;
};

[[noreturn]] void fail(const tv::fmt::FormatError& e, const std::string& where) {
  throw TickVaultError(where + ": " + e.message());
}

// ---- Batches ---------------------------------------------------------------------------

struct Column {
  std::string name;
  std::string format;                 // Arrow format string: "l", "C", "I", "tsn:UTC"
  std::shared_ptr<const void> owner;  // keeps `data` alive
  const void* data = nullptr;
};

template <typename T>
std::shared_ptr<std::vector<T>> own(std::vector<T>&& values) {
  if (values.empty()) {
    values.resize(1);  // Arrow wants a non-null data buffer even for length 0
  }
  return std::make_shared<std::vector<T>>(std::move(values));
}

template <typename T>
Column make_column(std::string name, std::string format,
                   const std::shared_ptr<std::vector<T>>& owned) {
  const void* data = owned->data();
  return Column{.name = std::move(name),
                .format = std::move(format),
                .owner = std::shared_ptr<const void>(owned, data),
                .data = data};
}

template <typename T>
Column make_column(std::string name, std::string format, std::vector<T> values) {
  return make_column(std::move(name), std::move(format), own(std::move(values)));
}

// One record batch: every column shares `length` rows starting at row `offset`.
struct Batch {
  std::vector<Column> columns;
  std::int64_t length = 0;
  std::int64_t offset = 0;
  std::vector<std::pair<std::string, std::string>> metadata;  // schema metadata
};

// Arrow's metadata encoding: int32 count, then int32-length-prefixed keys and values.
std::string encode_metadata(const std::vector<std::pair<std::string, std::string>>& kv) {
  std::string out;
  const auto put = [&out](std::int32_t v) {
    out.append(reinterpret_cast<const char*>(&v), sizeof v);  // native endianness, per spec
  };
  put(static_cast<std::int32_t>(kv.size()));
  for (const auto& [k, v] : kv) {
    put(static_cast<std::int32_t>(k.size()));
    out += k;
    put(static_cast<std::int32_t>(v.size()));
    out += v;
  }
  return out;
}

struct SchemaPrivate {
  std::string format;
  std::string name;
  std::string metadata;
  std::vector<ArrowSchema> children;
  std::vector<ArrowSchema*> child_ptrs;
};

void release_schema(ArrowSchema* s) {
  if (s == nullptr || s->release == nullptr) {
    return;
  }
  for (std::int64_t i = 0; i < s->n_children; ++i) {
    ArrowSchema* c = s->children[i];
    if (c->release != nullptr) {
      c->release(c);
    }
  }
  delete static_cast<SchemaPrivate*>(s->private_data);
  s->release = nullptr;
}

void fill_schema(ArrowSchema& s, std::string format, std::string name, std::string metadata,
                 std::size_t n_children, std::int64_t flags) {
  auto* p = new SchemaPrivate{.format = std::move(format),
                              .name = std::move(name),
                              .metadata = std::move(metadata),
                              .children = std::vector<ArrowSchema>(n_children),
                              .child_ptrs = {}};
  for (auto& c : p->children) {
    p->child_ptrs.push_back(&c);
  }
  s = ArrowSchema{.format = p->format.c_str(),
                  .name = p->name.c_str(),
                  .metadata = p->metadata.empty() ? nullptr : p->metadata.data(),
                  .flags = flags,
                  .n_children = static_cast<std::int64_t>(n_children),
                  .children = n_children > 0 ? p->child_ptrs.data() : nullptr,
                  .dictionary = nullptr,
                  .release = release_schema,
                  .private_data = p};
}

void export_schema(const Batch& b, ArrowSchema& out) {
  fill_schema(out, "+s", "", encode_metadata(b.metadata), b.columns.size(), 0);
  auto* p = static_cast<SchemaPrivate*>(out.private_data);
  for (std::size_t i = 0; i < b.columns.size(); ++i) {
    fill_schema(p->children[i], b.columns[i].format, b.columns[i].name, "", 0, 0);
  }
}

struct ArrayPrivate {
  std::shared_ptr<const void> owner;
  std::vector<const void*> buffers;
  std::vector<ArrowArray> children;
  std::vector<ArrowArray*> child_ptrs;
};

void release_array(ArrowArray* a) {
  if (a == nullptr || a->release == nullptr) {
    return;
  }
  for (std::int64_t i = 0; i < a->n_children; ++i) {
    ArrowArray* c = a->children[i];
    if (c->release != nullptr) {
      c->release(c);
    }
  }
  delete static_cast<ArrayPrivate*>(a->private_data);
  a->release = nullptr;
}

void export_array(const Batch& b, ArrowArray& out) {
  auto* root = new ArrayPrivate{.owner = nullptr,
                                .buffers = {nullptr},  // struct validity: no nulls
                                .children = std::vector<ArrowArray>(b.columns.size()),
                                .child_ptrs = {}};
  for (std::size_t i = 0; i < b.columns.size(); ++i) {
    const Column& c = b.columns[i];
    auto* p = new ArrayPrivate{
        .owner = c.owner, .buffers = {nullptr, c.data}, .children = {}, .child_ptrs = {}};
    root->children[i] = ArrowArray{.length = b.length,
                                   .null_count = 0,
                                   .offset = b.offset,
                                   .n_buffers = 2,
                                   .n_children = 0,
                                   .buffers = p->buffers.data(),
                                   .children = nullptr,
                                   .dictionary = nullptr,
                                   .release = release_array,
                                   .private_data = p};
    root->child_ptrs.push_back(&root->children[i]);
  }
  out = ArrowArray{.length = b.length,
                   .null_count = 0,
                   .offset = 0,
                   .n_buffers = 1,
                   .n_children = static_cast<std::int64_t>(b.columns.size()),
                   .buffers = root->buffers.data(),
                   .children = root->child_ptrs.empty() ? nullptr : root->child_ptrs.data(),
                   .dictionary = nullptr,
                   .release = release_array,
                   .private_data = root};
}

constexpr const char* kSchemaCapsule = "arrow_schema";
constexpr const char* kArrayCapsule = "arrow_array";

void schema_capsule_destructor(PyObject* cap) {
  auto* s = static_cast<ArrowSchema*>(PyCapsule_GetPointer(cap, kSchemaCapsule));
  if (s != nullptr) {
    release_schema(s);
    delete s;
  }
}

void array_capsule_destructor(PyObject* cap) {
  auto* a = static_cast<ArrowArray*>(PyCapsule_GetPointer(cap, kArrayCapsule));
  if (a != nullptr) {
    release_array(a);
    delete a;
  }
}

py::object schema_capsule(const Batch& b) {
  auto* s = new ArrowSchema{};
  export_schema(b, *s);
  return py::reinterpret_steal<py::object>(
      PyCapsule_New(s, kSchemaCapsule, schema_capsule_destructor));
}

py::object array_capsule(const Batch& b) {
  auto* a = new ArrowArray{};
  export_array(b, *a);
  return py::reinterpret_steal<py::object>(
      PyCapsule_New(a, kArrayCapsule, array_capsule_destructor));
}

// ---- Files -----------------------------------------------------------------------------

constexpr unsigned kColRecvTs = tv::fmt::cols::kRecvTs;
constexpr unsigned kColExchangeTs = tv::fmt::cols::kExchangeTs;
constexpr unsigned kColPrice = tv::fmt::cols::kPrice;
constexpr unsigned kColSize = tv::fmt::cols::kSize;
constexpr unsigned kColMeta = tv::fmt::cols::kMeta;

unsigned column_mask(const std::vector<std::string>& names) {
  unsigned mask = kColRecvTs;  // always needed for the time filter
  for (std::size_t i = 0; i < names.size(); ++i) {
    const std::string& n = names[i];
    if (std::find(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(i), n) !=
        names.begin() + static_cast<std::ptrdiff_t>(i)) {
      throw py::value_error("column '" + n + "' requested twice");
    }
    if (n == "recv_ts") {
      mask |= kColRecvTs;
    } else if (n == "exchange_ts") {
      mask |= kColExchangeTs;
    } else if (n == "price") {
      mask |= kColPrice;
    } else if (n == "size") {
      mask |= kColSize;
    } else if (n == "side" || n == "flags") {
      mask |= kColMeta;
    } else {
      throw py::value_error("unknown column '" + n +
                            "' (recv_ts, exchange_ts, side, price, size, flags)");
    }
  }
  return mask;
}

class File {
 public:
  explicit File(const std::string& path) : path_(path) {
    auto r = tv::fmt::Reader::open(path);
    if (!r) {
      fail(r.error(), path);
    }
    reader_ = std::make_unique<tv::fmt::Reader>(std::move(*r));
    rec_ = std::make_unique<tv::fmt::Reconstructor>(*reader_);
    for (const auto& g : reader_->groups()) {
      first_ts_ = std::min(first_ts_, g.min_ts);
      last_ts_ = std::max(last_ts_, g.max_ts);
    }
  }

  [[nodiscard]] std::string exchange() const {
    return std::string(tv::to_string(reader().exchange()));
  }
  [[nodiscard]] std::string symbol() const { return std::string(reader().symbol().view()); }
  [[nodiscard]] std::uint64_t events() const { return reader().event_count(); }
  [[nodiscard]] std::size_t groups() const { return reader().groups().size(); }
  [[nodiscard]] std::uint64_t file_size() const { return reader().file_size(); }
  [[nodiscard]] std::optional<std::int64_t> first_ts() const {
    return events() > 0 ? std::optional(first_ts_) : std::nullopt;
  }
  [[nodiscard]] std::optional<std::int64_t> last_ts() const {
    return events() > 0 ? std::optional(last_ts_) : std::nullopt;
  }
  [[nodiscard]] const std::string& path() const { return path_; }

  void close() {
    const std::scoped_lock lock(mu_);
    rec_.reset();
    reader_.reset();
  }
  [[nodiscard]] bool closed() const { return reader_ == nullptr; }

  // Columns side (0 bid, 1 ask), level (0 = best), price, size: bids best first, then asks.
  Batch book_at(std::int64_t t, std::size_t depth) {
    tv::fmt::FlatBook book;
    {
      const py::gil_scoped_release nogil;
      const std::scoped_lock lock(mu_);
      check_open();
      if (auto e = rec_->book_at(t, book, depth); !e) {
        fail(e.error(), path_ + ": book_at");
      }
    }
    const std::size_t n = book.bid_count() + book.ask_count();
    std::vector<std::uint8_t> side;
    std::vector<std::uint32_t> level;
    std::vector<std::int64_t> price;
    std::vector<std::int64_t> size;
    side.reserve(n);
    level.reserve(n);
    price.reserve(n);
    size.reserve(n);
    for (std::size_t i = 0; i < book.bid_count(); ++i) {
      side.push_back(0);
      level.push_back(static_cast<std::uint32_t>(i));
      price.push_back(book.bid(i).price);
      size.push_back(book.bid(i).size);
    }
    for (std::size_t i = 0; i < book.ask_count(); ++i) {
      side.push_back(1);
      level.push_back(static_cast<std::uint32_t>(i));
      price.push_back(book.ask(i).price);
      size.push_back(book.ask(i).size);
    }
    Batch b;
    b.length = static_cast<std::int64_t>(n);
    b.columns.push_back(make_column("side", "C", std::move(side)));
    b.columns.push_back(make_column("level", "I", std::move(level)));
    b.columns.push_back(make_column("price", "l", std::move(price)));
    b.columns.push_back(make_column("size", "l", std::move(size)));
    b.metadata = feed_metadata();
    b.metadata.emplace_back("tickvault.at", std::to_string(t));
    return b;
  }

  // Events whose time key (running max of recv_ts, as book_at uses) is in [t0, t1]: one batch
  // per row group, each a zero-copy slice of the decoded columns. Groups decode on `threads`
  // threads (0: one per hardware thread).
  std::vector<Batch> scan(std::int64_t t0, std::int64_t t1, const std::vector<std::string>& names,
                          unsigned threads) {
    const unsigned mask = column_mask(names);
    std::vector<std::size_t> picked;
    std::vector<tv::fmt::GroupColumns> cols;
    {
      const py::gil_scoped_release nogil;
      const std::scoped_lock lock(mu_);
      check_open();
      const auto groups = reader_->groups();
      for (std::size_t g = 0; g < groups.size(); ++g) {
        if (groups[g].end_key >= t0 && groups[g].start_key <= t1) {
          picked.push_back(g);
        }
      }
      cols.resize(picked.size());
      decode(picked, mask, threads, cols);
    }
    std::vector<Batch> out;
    const auto groups = reader().groups();
    for (std::size_t k = 0; k < picked.size(); ++k) {
      auto& c = cols[k];
      // The key is non-decreasing, so the rows in range are one contiguous run.
      std::int64_t key = groups[picked[k]].start_key;
      std::size_t lo = c.rows;
      std::size_t hi = c.rows;
      for (std::size_t i = 0; i < c.rows; ++i) {
        key = std::max(key, c.recv_ts[i]);
        if (lo == c.rows && key >= t0) {
          lo = i;
        }
        if (key > t1) {
          hi = i;
          break;
        }
      }
      if (lo >= hi) {
        continue;
      }
      Batch b;
      b.offset = static_cast<std::int64_t>(lo);
      b.length = static_cast<std::int64_t>(hi - lo);
      // The decoded vectors become the Arrow buffers (moved once, not copied).
      const auto recv_ts = own(std::move(c.recv_ts));
      const auto exchange_ts = own(std::move(c.exchange_ts));
      const auto price = own(std::move(c.price));
      const auto size = own(std::move(c.size));
      for (const auto& n : names) {
        if (n == "recv_ts") {
          b.columns.push_back(make_column("recv_ts", "tsn:UTC", recv_ts));
        } else if (n == "exchange_ts") {
          b.columns.push_back(make_column("exchange_ts", "tsn:UTC", exchange_ts));
        } else if (n == "price") {
          b.columns.push_back(make_column("price", "l", price));
        } else if (n == "size") {
          b.columns.push_back(make_column("size", "l", size));
        } else if (n == "side" || n == "flags") {
          // Unpacked from the meta byte: the one derived (copied) column.
          std::vector<std::uint8_t> v(c.rows);
          for (std::size_t i = 0; i < c.rows; ++i) {
            v[i] = n == "side" ? static_cast<std::uint8_t>(c.side(i)) : c.flags(i);
          }
          b.columns.push_back(make_column(n, "C", std::move(v)));
        }
      }
      b.metadata = feed_metadata();
      out.push_back(std::move(b));
    }
    return out;
  }

  // An empty batch with the scan schema, for tables with no rows.
  [[nodiscard]] Batch empty_scan(const std::vector<std::string>& names) const {
    static_cast<void>(column_mask(names));
    Batch b;
    for (const auto& n : names) {
      if (n == "side" || n == "flags") {
        b.columns.push_back(make_column(n, "C", std::vector<std::uint8_t>{}));
      } else {
        const bool ts = n == "recv_ts" || n == "exchange_ts";
        b.columns.push_back(make_column(n, ts ? "tsn:UTC" : "l", std::vector<std::int64_t>{}));
      }
    }
    b.metadata = feed_metadata();
    return b;
  }

 private:
  [[nodiscard]] const tv::fmt::Reader& reader() const {
    if (reader_ == nullptr) {
      throw TickVaultError(path_ + ": file is closed");
    }
    return *reader_;
  }
  void check_open() const {
    if (reader_ == nullptr) {
      throw TickVaultError(path_ + ": file is closed");
    }
  }

  [[nodiscard]] std::vector<std::pair<std::string, std::string>> feed_metadata() const {
    return {{"tickvault.exchange", exchange()},
            {"tickvault.symbol", symbol()},
            {"tickvault.scale", std::to_string(tv::kScaleDecimals)}};
  }

  // Decode `picked` groups into `out` (same order) on up to `threads` threads.
  void decode(const std::vector<std::size_t>& picked, unsigned mask, unsigned threads,
              std::vector<tv::fmt::GroupColumns>& out) {
    unsigned n = threads == 0 ? std::max(1U, std::thread::hardware_concurrency()) : threads;
    n = static_cast<unsigned>(std::min<std::size_t>(n, picked.size()));
    if (n <= 1) {
      for (std::size_t k = 0; k < picked.size(); ++k) {
        if (auto e = reader_->read_columns(picked[k], mask, out[k]); !e) {
          fail(e.error(), path_ + ": group " + std::to_string(picked[k]));
        }
      }
      return;
    }
    std::vector<std::optional<tv::fmt::FormatError>> errors(n);
    std::vector<std::thread> pool;
    pool.reserve(n);
    for (unsigned w = 0; w < n; ++w) {
      pool.emplace_back([&, w] {
        auto dec = reader_->decoder();
        for (std::size_t k = w; k < picked.size(); k += n) {
          if (auto e = dec.read_columns(picked[k], mask, out[k]); !e) {
            errors[w] = e.error();
            return;
          }
        }
      });
    }
    for (auto& t : pool) {
      t.join();
    }
    for (const auto& e : errors) {
      if (e) {
        fail(*e, path_ + ": scan");
      }
    }
  }

  std::string path_;
  std::unique_ptr<tv::fmt::Reader> reader_;
  std::unique_ptr<tv::fmt::Reconstructor> rec_;
  std::mutex mu_;
  std::int64_t first_ts_ = std::numeric_limits<std::int64_t>::max();
  std::int64_t last_ts_ = std::numeric_limits<std::int64_t>::min();
};

// Write a .tvc file from columns, for tests and small fixtures. exchange_ts = recv_ts, no seq.
void write_tvc(const std::string& path, const std::string& exchange, const std::string& symbol,
               const std::vector<std::int64_t>& recv_ts, const std::vector<std::uint8_t>& side,
               const std::vector<std::int64_t>& price, const std::vector<std::int64_t>& size,
               const std::vector<std::uint8_t>& flags, std::uint32_t rows_per_group,
               std::uint32_t keyframe_rows) {
  const std::size_t n = recv_ts.size();
  if (side.size() != n || price.size() != n || size.size() != n || flags.size() != n) {
    throw py::value_error("columns must have the same length");
  }
  const auto ex = tv::exchange_from_name(exchange);
  const auto sym = tv::Symbol::make(symbol);
  if (!ex || !sym) {
    throw py::value_error("bad exchange or symbol");
  }
  auto w = tv::fmt::Writer::create(
      path, *ex, *sym,
      tv::fmt::WriterOptions{.rows_per_group = rows_per_group, .keyframe_rows = keyframe_rows});
  if (!w) {
    fail(w.error(), path);
  }
  for (std::size_t i = 0; i < n; ++i) {
    const tv::BookEvent ev{.exchange = *ex,
                           .symbol = *sym,
                           .exchange_ts_ns = recv_ts[i],
                           .recv_ts_ns = recv_ts[i],
                           .side = side[i] == 0 ? tv::Side::kBid : tv::Side::kAsk,
                           .price = tv::Price{price[i]},
                           .size = tv::Size{size[i]},
                           .flags = static_cast<std::uint8_t>(flags[i] & tv::flags::kAll),
                           .seq = tv::SeqNone{}};
    if (auto e = w->append(ev); !e) {
      fail(e.error(), path);
    }
  }
  if (auto e = w->finish(); !e) {
    fail(e.error(), path);
  }
}

}  // namespace

PYBIND11_MODULE(_native, m) {
  m.doc() = "TickVault .tvc reader (Arrow C Data Interface)";
  py::register_exception<TickVaultError>(m, "TickVaultError");
  m.attr("SCALE_DECIMALS") = tv::kScaleDecimals;

  py::class_<Batch>(m, "Batch")
      .def_property_readonly("num_rows", [](const Batch& b) { return b.length; })
      .def("__arrow_c_schema__", [](const Batch& b) { return schema_capsule(b); })
      .def(
          "__arrow_c_array__",
          [](const Batch& b, const py::object& requested_schema) {
            if (!requested_schema.is_none()) {
              throw py::value_error("schema conversion is not supported");
            }
            return py::make_tuple(schema_capsule(b), array_capsule(b));
          },
          py::arg("requested_schema") = py::none())
      .def(
          "buffer_address",
          [](const Batch& b, const std::string& name) {
            for (const auto& c : b.columns) {
              if (c.name == name) {
                return reinterpret_cast<std::uintptr_t>(c.data);
              }
            }
            throw py::key_error(name);
          },
          "Address of a column's data buffer (for zero-copy checks).");

  py::class_<File>(m, "File")
      .def(py::init<const std::string&>(), py::arg("path"))
      .def_property_readonly("path", &File::path)
      .def_property_readonly("exchange", &File::exchange)
      .def_property_readonly("symbol", &File::symbol)
      .def_property_readonly("events", &File::events)
      .def_property_readonly("groups", &File::groups)
      .def_property_readonly("file_size", &File::file_size)
      .def_property_readonly("first_ts", &File::first_ts)
      .def_property_readonly("last_ts", &File::last_ts)
      .def_property_readonly("closed", &File::closed)
      .def("close", &File::close)
      .def("book_at", &File::book_at, py::arg("t"), py::arg("depth") = 0)
      .def("scan", &File::scan, py::arg("t0"), py::arg("t1"), py::arg("columns"),
           py::arg("threads") = 0)
      .def("empty_scan", &File::empty_scan, py::arg("columns"));

  m.def("write_tvc", &write_tvc, py::arg("path"), py::arg("exchange"), py::arg("symbol"),
        py::arg("recv_ts"), py::arg("side"), py::arg("price"), py::arg("size"), py::arg("flags"),
        py::arg("rows_per_group") = 4096, py::arg("keyframe_rows") = 65536);
}
