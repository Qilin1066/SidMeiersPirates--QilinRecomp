// qilin info's JSON form of a loaded image (a tool, so std::format is fine
// here; the loader itself is runtime code, see strf.hpp).
#include "image.hpp"
#include "json.hpp"

namespace qilin {

std::string Image::to_json() const {
    JsonWriter j(true);
    j.begin_object();
    j.key("base").hex32(base);
    j.key("preferred_base").hex32(preferred_base);
    j.key("entry").hex32(entry);
    j.kv("dll", dll());
    j.kv("subsystem", uint32_t(subsystem));
    j.key("timestamp").hex32(timestamp);
    j.key("characteristics").hex32(characteristics);
    j.kv("size_image", size_image);
    j.kv("stack_reserve", stack_reserve);
    j.kv("stack_commit", stack_commit);
    j.kv("heap_reserve", heap_reserve);
    j.kv("heap_commit", heap_commit);
    j.key("debug_path");
    if (debug_path.empty()) j.null(); else j.value(debug_path);
    j.key("sections").begin_array();
    for (const Section& s : sections) {
        j.begin_object();
        j.kv("name", s.name);
        j.key("flags").hex32(s.flags);
        j.key("va").hex32(s.va);
        j.kv("vsize", s.vsize);
        j.key("raw").hex32(s.raw);
        j.kv("rsize", s.rsize);
        j.kv("writable", s.writable());
        j.kv("code", s.code);
        j.end_object();
    }
    j.end_array();
    j.kv("imports", imports.size());
    j.key("import_table").hex32(iat_lo);
    j.key("import_table_end").hex32(iat_hi);
    j.kv("relocations", relocations.size());
    j.key("exports").begin_array();
    for (const Export& e : exports) {
        j.begin_object();
        j.kv("name", e.name);
        j.kv("ordinal", e.ordinal);
        if (e.forward.empty()) j.key("address").hex32(e.address);
        else j.kv("forward", e.forward);
        j.end_object();
    }
    j.end_array();
    j.key("resources").begin_array();
    for (const Resource& r : resources) {
        j.begin_object();
        j.kv("type", r.type);
        j.kv("name", r.name);
        j.kv("language", r.language);
        j.key("address").hex32(r.address);
        j.kv("size", r.size);
        j.end_object();
    }
    j.end_array();
    j.key("tls");
    if (!tls.directory) {
        j.null();
    } else {
        j.begin_object();
        j.key("data").hex32(tls.data_lo);
        j.key("data_end").hex32(tls.data_hi);
        j.key("index").hex32(tls.index);
        j.kv("zero_fill", tls.zero_fill);
        j.key("callbacks").begin_array();
        for (uint32_t a : tls.callbacks) j.hex32(a);
        j.end_array();
        j.end_object();
    }
    j.key("security_cookie").hex32(security_cookie);
    j.key("safe_handlers");
    if (!has_safe_handlers) {
        j.null();
    } else {
        j.begin_array();
        for (uint32_t a : safe_handlers) j.hex32(a);
        j.end_array();
    }
    j.end_object();
    return j.str();
}

}  // namespace qilin
