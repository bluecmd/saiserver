#include "src/tui_rpc.h"
extern "C" {
#include <sai.h>
}
#include <arpa/inet.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iomanip>
#include <limits>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <tuple>
#include <vector>

namespace tui_rpc {
namespace {
using Attrs = std::map<std::string, std::string>;
std::mutex mutex;
// Lock order: operation -> responder control -> SAI mutex. Never call the
// responder (including status/list) while holding the SAI mutex.
std::mutex operation;
std::atomic<bool> bounded{false};
bool ipv6_opt_in = false;
void mutation_guard() {
    if (interface_address::status().addresses)
        throw interface_address::Error(SAI_STATUS_OBJECT_IN_USE,
            "remove all interface_address objects before SAI topology mutations");
}
sai_tui::Object address_object(const interface_address::Observation& obs) {
    sai_tui::Object out; out.kind = "interface_address"; out.key = obs.key;
    out.attributes = obs.attributes; return out;
}
Attrs backend_attributes() {
    const auto s = interface_address::status();
    const bool enabled = s.running && ipv6_opt_in;
    return {{"preset_api", enabled ? "1" : "0"},
            {"interface_address_backend", enabled ? "enabled" :
                (bounded.load() && (!s.running || s.last_status != SAI_STATUS_SUCCESS) ? "failed" : "disabled")},
            {"interface_address_last_status", std::to_string(s.last_status)},
            {"interface_address_last_error", s.last_error}};
}
// Enumeration hints only: no requested or observed attribute values are cached.
std::map<uint64_t, std::set<std::pair<std::string, std::string>>> managed;
[[noreturn]] void fail(sai_status_t status, const std::string& message) {
    sai_tui::RpcError e; e.status = status; e.message = message; throw e;
}
void check(sai_status_t s, const std::string& op) { if (s != SAI_STATUS_SUCCESS) fail(s, op); }
[[noreturn]] void invalid(const std::string& s) { fail(SAI_STATUS_INVALID_PARAMETER, s); }
std::string hex(uint64_t n) { std::ostringstream s; s << "0x" << std::hex << n; return s.str(); }
uint64_t number(const std::string& s, uint64_t max, bool oid = false) {
    size_t i = 0; unsigned base = 10;
    if (oid && s.size() > 2 && s[0] == '0' && s[1] == 'x') { base = 16; i = 2; }
    if (i == s.size() || s.empty() || s.size() > 32) invalid("invalid unsigned integer: " + s);
    uint64_t n = 0;
    for (; i < s.size(); ++i) {
        char c = s[i]; unsigned d = c >= '0' && c <= '9' ? c - '0' :
            c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : 99;
        if (d >= base || d > max || n > (max - d) / base) invalid("invalid/out-of-range integer: " + s);
        n = n * base + d;
    }
    return n;
}
sai_object_id_t oid(const std::string& s, bool zero = false) {
    auto n = number(s, UINT64_MAX, true); if (!zero && !n) invalid("null OID is not allowed"); return n;
}
bool boolean(const std::string& s) { if (s == "true") return true; if (s == "false") return false; invalid("expected true/false: " + s); }
std::string boolean(bool b) { return b ? "true" : "false"; }
sai_ip_address_t ip(const std::string& s) {
    if (s.empty() || s.size() >= INET6_ADDRSTRLEN || s.find('\0') != std::string::npos) invalid("invalid IP address");
    sai_ip_address_t a{};
    if (inet_pton(AF_INET, s.c_str(), &a.addr.ip4) == 1) a.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    else if (inet_pton(AF_INET6, s.c_str(), a.addr.ip6) == 1) a.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
    else invalid("invalid IP address: " + s);
    return a;
}
std::string iptext(const sai_ip_address_t& a) {
    char b[INET6_ADDRSTRLEN];
    if (a.addr_family != SAI_IP_ADDR_FAMILY_IPV4 && a.addr_family != SAI_IP_ADDR_FAMILY_IPV6)
        fail(SAI_STATUS_NOT_SUPPORTED, "getter returned unknown IP address family");
    const void* p = a.addr_family == SAI_IP_ADDR_FAMILY_IPV4 ? static_cast<const void*>(&a.addr.ip4) : a.addr.ip6;
    if (!inet_ntop(a.addr_family == SAI_IP_ADDR_FAMILY_IPV4 ? AF_INET : AF_INET6, p, b, sizeof(b)))
        fail(SAI_STATUS_FAILURE, "cannot format SAI IP address");
    return b;
}
sai_ip_prefix_t prefix(const std::string& s) {
    auto slash = s.find('/'); if (slash == std::string::npos) invalid("CIDR requires prefix length: " + s);
    auto a = ip(s.substr(0, slash)); unsigned bits = a.addr_family == SAI_IP_ADDR_FAMILY_IPV4 ? 32 : 128;
    unsigned n = number(s.substr(slash + 1), bits);
    sai_ip_prefix_t p{}; p.addr_family = a.addr_family; p.addr = a.addr;
    auto* mask = reinterpret_cast<uint8_t*>(&p.mask); auto* data = reinterpret_cast<uint8_t*>(&p.addr);
    for (unsigned i = 0; i < bits / 8; ++i) {
        mask[i] = n >= 8 ? 255 : n ? uint8_t(255 << (8 - n)) : 0;
        n = n >= 8 ? n - 8 : 0; data[i] &= mask[i];
    }
    return p;
}
std::string prefixtext(const sai_ip_prefix_t& p) {
    sai_ip_address_t a{}; a.addr_family = p.addr_family; a.addr = p.addr;
    unsigned bits = p.addr_family == SAI_IP_ADDR_FAMILY_IPV4 ? 32 : 128, n = 0; bool end = false;
    const auto* m = reinterpret_cast<const uint8_t*>(&p.mask);
    for (unsigned i = 0; i < bits; ++i) {
        bool bit = m[i / 8] & (128 >> (i % 8));
        if (bit && end) fail(SAI_STATUS_FAILURE, "getter returned noncontiguous IP mask");
        if (bit) ++n; else end = true;
    }
    return iptext(a) + "/" + std::to_string(n);
}
void mac(const std::string& s, uint8_t* out) {
    if (s.size() != 17) invalid("MAC must have six two-digit octets");
    for (unsigned i = 0; i < 6; ++i) {
        if (i && s[3*i-1] != ':') invalid("invalid MAC: " + s);
        out[i] = number("0x" + s.substr(3*i, 2), 255, true);
    }
}
std::string mactext(const uint8_t* p) {
    std::ostringstream s; s << std::hex << std::setfill('0');
    for (unsigned i = 0; i < 6; ++i) { if (i) s << ':'; s << std::setw(2) << unsigned(p[i]); } return s.str();
}
std::pair<std::string, std::string> splitkey(const std::string& s) {
    auto p = s.find('@'); if (p == std::string::npos || s.find('@', p+1) != std::string::npos) invalid("expected OID@address key");
    return {s.substr(0,p), s.substr(p+1)};
}
struct Key {
    sai_object_id_t id = 0;
    sai_neighbor_entry_t neighbor{}; sai_route_entry_t route{}; sai_fdb_entry_t fdb{};
    std::string text;
};
Key key(uint64_t sw, const std::string& kind, const std::string& text) {
    Key k;
    if (kind == "neighbor" || kind == "route" || kind == "fdb") {
        auto parts = splitkey(text); auto id = oid(parts.first);
        if (kind == "neighbor") { k.neighbor.switch_id = sw; k.neighbor.rif_id = id; k.neighbor.ip_address = ip(parts.second); k.text = hex(id) + "@" + iptext(k.neighbor.ip_address); }
        if (kind == "route") { k.route.switch_id = sw; k.route.vr_id = id; k.route.destination = prefix(parts.second); k.text = hex(id) + "@" + prefixtext(k.route.destination); }
        if (kind == "fdb") { k.fdb.switch_id = sw; k.fdb.bv_id = id; mac(parts.second, k.fdb.mac_address); k.text = hex(id) + "@" + mactext(k.fdb.mac_address); }
    } else { k.id = oid(text); k.text = hex(k.id); }
    return k;
}
template<class T> T* api(sai_api_t id) {
    T* p = nullptr; check(sai_api_query(id, reinterpret_cast<void**>(&p)), "SAI API query " + std::to_string(id));
    if (!p) fail(SAI_STATUS_NOT_SUPPORTED, "SAI API query returned null table");
    return p;
}
struct Ops {
    sai_create_vlan_fn create = nullptr;
    sai_remove_vlan_fn remove = nullptr;
    sai_set_vlan_attribute_fn set = nullptr;
    sai_get_vlan_attribute_fn get = nullptr;
};
Ops ops(const std::string& k) {
    Ops o;
#define OPS(K, API, TYPE, NAME) if (k == K) { auto p = api<TYPE>(API); o.create = p->create_##NAME; o.remove = p->remove_##NAME; o.set = p->set_##NAME##_attribute; o.get = p->get_##NAME##_attribute; return o; }
    OPS("port", SAI_API_PORT, sai_port_api_t, port)
    OPS("mirror_session", SAI_API_MIRROR, sai_mirror_api_t, mirror_session)
    OPS("vlan", SAI_API_VLAN, sai_vlan_api_t, vlan)
    OPS("vlan_member", SAI_API_VLAN, sai_vlan_api_t, vlan_member)
    OPS("bridge_port", SAI_API_BRIDGE, sai_bridge_api_t, bridge_port)
    OPS("bridge", SAI_API_BRIDGE, sai_bridge_api_t, bridge)
    OPS("virtual_router", SAI_API_VIRTUAL_ROUTER, sai_virtual_router_api_t, virtual_router)
    OPS("router_interface", SAI_API_ROUTER_INTERFACE, sai_router_interface_api_t, router_interface)
    OPS("next_hop", SAI_API_NEXT_HOP, sai_next_hop_api_t, next_hop)
    OPS("acl_table", SAI_API_ACL, sai_acl_api_t, acl_table)
    OPS("acl_entry", SAI_API_ACL, sai_acl_api_t, acl_entry)
    OPS("acl_group", SAI_API_ACL, sai_acl_api_t, acl_table_group)
    OPS("acl_group_member", SAI_API_ACL, sai_acl_api_t, acl_table_group_member)
    OPS("tam_report", SAI_API_TAM, sai_tam_api_t, tam_report)
    OPS("tam_int", SAI_API_TAM, sai_tam_api_t, tam_int)
#undef OPS
    if (k == "switch") { auto p = api<sai_switch_api_t>(SAI_API_SWITCH); o.get = p->get_switch_attribute; return o; }
    invalid("unsupported kind: " + k);
}
void kindcheck(const std::string& k) {
    static const std::set<std::string> kinds = {"switch", "bridge", "port", "vlan", "bridge_port", "vlan_member", "virtual_router", "router_interface", "next_hop", "neighbor", "route", "acl_table", "acl_entry", "acl_group", "acl_group_member", "mirror_session", "fdb", "tam_report", "tam_int"};
    if (!kinds.count(k)) invalid("unsupported kind: " + k);
}
sai_status_t rawget(const std::string& kind, const Key& k, sai_attribute_t* a) {
    if (kind == "neighbor") { auto p = api<sai_neighbor_api_t>(SAI_API_NEIGHBOR); return p->get_neighbor_entry_attribute ? p->get_neighbor_entry_attribute(&k.neighbor, 1, a) : SAI_STATUS_NOT_SUPPORTED; }
    if (kind == "route") { auto p = api<sai_route_api_t>(SAI_API_ROUTE); return p->get_route_entry_attribute ? p->get_route_entry_attribute(&k.route, 1, a) : SAI_STATUS_NOT_SUPPORTED; }
    if (kind == "fdb") { auto p = api<sai_fdb_api_t>(SAI_API_FDB); return p->get_fdb_entry_attribute ? p->get_fdb_entry_attribute(&k.fdb, 1, a) : SAI_STATUS_NOT_SUPPORTED; }
    auto o = ops(kind); return o.get ? o.get(k.id, 1, a) : SAI_STATUS_NOT_SUPPORTED;
}
sai_attribute_t read(const std::string& kind, const Key& k, sai_attr_id_t id) {
    sai_attribute_t a{}; a.id = id; check(rawget(kind, k, &a), "get " + kind + " " + k.text + " attr " + std::to_string(id)); return a;
}
// Reads a SAI list attribute, growing the buffer as the SDK reports its size.
// The first call is a size query (count 0, NULL list): most SDKs answer
// BUFFER_OVERFLOW, but some (e.g. SONiC's libsaivs) answer SUCCESS with the
// required count. Any other SUCCESS above the supplied capacity is invalid.
template <typename T, typename List>
std::vector<T> getlist(const std::string& kind, const Key& k, sai_attr_id_t id, List sai_attribute_value_t::*member,
                       const std::string& what) {
    std::vector<T> v;
    for (unsigned tries = 0; tries < 4; ++tries) {
        sai_attribute_t a{}; a.id = id; (a.value.*member).count = v.size(); (a.value.*member).list = v.empty() ? nullptr : v.data();
        auto s = rawget(kind, k, &a);
        const auto count = (a.value.*member).count;
        if (s == SAI_STATUS_SUCCESS && count <= v.size()) { v.resize(count); return v; }
        if (s == SAI_STATUS_SUCCESS && !v.empty()) fail(SAI_STATUS_FAILURE, "SAI " + what + " count exceeds supplied capacity");
        if (s != SAI_STATUS_SUCCESS && s != SAI_STATUS_BUFFER_OVERFLOW) check(s, "get " + what + " " + kind + " " + k.text + " attr " + std::to_string(id));
        if (count > 65536 || count <= v.size()) fail(SAI_STATUS_FAILURE, "invalid/oversized SAI " + what + " size");
        v.resize(count);
    }
    fail(SAI_STATUS_FAILURE, "SAI " + what + " changed repeatedly during read");
}
std::vector<sai_object_id_t> list(const std::string& kind, const Key& k, sai_attr_id_t id) {
    return getlist<sai_object_id_t>(kind, k, id, &sai_attribute_value_t::objlist, "list");
}
std::string oidlist(const std::vector<sai_object_id_t>& v) {
    std::string s; for (auto id : v) { if (!s.empty()) s += ','; s += hex(id); } return s;
}
std::vector<sai_object_id_t> parse_oidlist(const std::string& s) {
    std::vector<sai_object_id_t> ids; std::set<sai_object_id_t> seen;
    if (s.empty()) return ids;
    size_t start = 0;
    do {
        auto end = s.find(',', start);
        auto id = oid(s.substr(start, end == std::string::npos ? end : end - start));
        if (!seen.insert(id).second) invalid("duplicate OID in list");
        ids.push_back(id);
        if (ids.size() > 65536) invalid("OID list exceeds 65536 entries");
        if (end == std::string::npos) break;
        start = end + 1;
    } while (true);
    return ids;
}
enum Type { BOOL, U8, U16, U32, OID, NULL_OID, MAC, IP, IPV4, STAGE, LEARNING, TAGGING, ROUTE_ACTION, ACL_ACTION, MATCH4, MATCH6, MATCH_MAC, L4_PORT, PROTOCOL, INT,
            TAM_REPORT_TYPE, TAM_INT_TYPE, TAM_INT_PRESENCE, TAM_INT_ACTION };
// Broadcom's private SAI_TAM_INT_ATTR_EXTENSIONS_REPORT_ID (vendor
// experimental/saitamextensions.h): a TAM_REPORT OID that its IFA2 TAM INT
// create requires in addition to the public SAI_TAM_INT_ATTR_REPORT_ID.
constexpr sai_attr_id_t TAM_INT_EXTENSIONS_REPORT_ID = 0x20000000;
struct Symbol { const char* name; int32_t value; };
const std::vector<Symbol>& symbols(Type t) {
    static const std::vector<Symbol> none;
    static const std::vector<Symbol> report = {
        {"sflow", SAI_TAM_REPORT_TYPE_SFLOW}, {"ipfix", SAI_TAM_REPORT_TYPE_IPFIX}, {"proto", SAI_TAM_REPORT_TYPE_PROTO},
        {"thrift", SAI_TAM_REPORT_TYPE_THRIFT}, {"json", SAI_TAM_REPORT_TYPE_JSON}, {"p4_extn", SAI_TAM_REPORT_TYPE_P4_EXTN},
        {"histogram", SAI_TAM_REPORT_TYPE_HISTOGRAM}, {"vendor_extn", SAI_TAM_REPORT_TYPE_VENDOR_EXTN},
        {"genetlink", SAI_TAM_REPORT_TYPE_GENETLINK}};
    static const std::vector<Symbol> type = {
        {"ioam", SAI_TAM_INT_TYPE_IOAM}, {"ifa1", SAI_TAM_INT_TYPE_IFA1}, {"ifa2", SAI_TAM_INT_TYPE_IFA2},
        {"p4_int_1", SAI_TAM_INT_TYPE_P4_INT_1}, {"p4_int_2", SAI_TAM_INT_TYPE_P4_INT_2},
        {"direct_export", SAI_TAM_INT_TYPE_DIRECT_EXPORT}, {"ifa1_tailstamp", SAI_TAM_INT_TYPE_IFA1_TAILSTAMP}};
    static const std::vector<Symbol> presence = {
        {"undefined", SAI_TAM_INT_PRESENCE_TYPE_UNDEFINED}, {"pb", SAI_TAM_INT_PRESENCE_TYPE_PB},
        {"l3_protocol", SAI_TAM_INT_PRESENCE_TYPE_L3_PROTOCOL}, {"dscp", SAI_TAM_INT_PRESENCE_TYPE_DSCP},
        {"eth_type", SAI_TAM_INT_PRESENCE_TYPE_ETH_TYPE}};
    return t == TAM_REPORT_TYPE ? report : t == TAM_INT_TYPE ? type : t == TAM_INT_PRESENCE ? presence : none;
}
int32_t symbol(Type t, const std::string& s) {
    std::string names;
    for (const auto& sym : symbols(t)) { if (s == sym.name) return sym.value; names += (names.empty() ? "" : "/") + std::string(sym.name); }
    invalid("expected " + names + ": " + s);
}
// Unnamed values are observations, reported as numbers rather than refused.
std::string symbolname(Type t, int32_t v) {
    for (const auto& sym : symbols(t)) if (sym.value == v) return sym.name;
    return std::to_string(v);
}
// ACL table bind points and action types: comma-separated create-only lists.
const std::vector<Symbol> bind_points = {{"port", SAI_ACL_BIND_POINT_TYPE_PORT}, {"switch", SAI_ACL_BIND_POINT_TYPE_SWITCH}};
const std::vector<Symbol> action_types = {{"packet_action", SAI_ACL_ACTION_TYPE_PACKET_ACTION}, {"tam_int", SAI_ACL_ACTION_TYPE_TAM_INT_OBJECT}};
std::vector<int32_t> symbollist(const std::vector<Symbol>& table, const std::string& s, const std::string& what) {
    std::vector<int32_t> out; size_t start = 0;
    while (true) {
        auto end = s.find(',', start); auto item = s.substr(start, end == std::string::npos ? end : end - start);
        auto it = std::find_if(table.begin(), table.end(), [&](const Symbol& sym) { return item == sym.name; });
        if (it == table.end()) invalid("unknown " + what + ": " + item);
        if (std::find(out.begin(), out.end(), it->value) != out.end()) invalid("duplicate " + what + ": " + item);
        out.push_back(it->value);
        if (end == std::string::npos) return out;
        start = end + 1;
    }
}
std::string symbollisttext(const std::vector<Symbol>& table, const std::vector<int32_t>& v) {
    std::string s;
    for (auto n : v) {
        auto it = std::find_if(table.begin(), table.end(), [&](const Symbol& sym) { return n == sym.value; });
        if (!s.empty()) s += ',';
        s += it == table.end() ? std::to_string(n) : it->name;
    }
    return s;
}
// Getters this bounded API cannot rely on: the TAM objects and the ACL TAM
// action. Unless the current mutation wrote the field, any getter failure is
// reported as unavailable.<name>, never as a value.
bool optional_read(const std::string& kind, const std::string& name) {
    return kind == "tam_report" || kind == "tam_int" || (kind == "acl_entry" && name == "tam_int");
}
struct Field { const char* name; sai_attr_id_t id; Type type; bool writable; bool required; };
std::vector<Field> fields(const std::string& k) {
#define F(N, ID, T, W, R) {N, ID, T, W, R}
    if (k == "port") return {F("drop_tagged", SAI_PORT_ATTR_DROP_TAGGED, BOOL, true, false), F("drop_untagged", SAI_PORT_ATTR_DROP_UNTAGGED, BOOL, true, false), F("admin", SAI_PORT_ATTR_ADMIN_STATE, BOOL, true, false), F("pvid", SAI_PORT_ATTR_PORT_VLAN_ID, U16, true, false), F("ingress_acl", SAI_PORT_ATTR_INGRESS_ACL, NULL_OID, true, false), F("egress_acl", SAI_PORT_ATTR_EGRESS_ACL, NULL_OID, true, false), F("speed", SAI_PORT_ATTR_SPEED, U32, true, false), F("oper_status", SAI_PORT_ATTR_OPER_STATUS, INT, false, false)};
    if (k == "mirror_session") return {
        F("monitor_port", SAI_MIRROR_SESSION_ATTR_MONITOR_PORT, OID, true, true),
        F("src_ip", SAI_MIRROR_SESSION_ATTR_SRC_IP_ADDRESS, IPV4, true, true),
        F("dst_ip", SAI_MIRROR_SESSION_ATTR_DST_IP_ADDRESS, IPV4, true, true),
        F("src_mac", SAI_MIRROR_SESSION_ATTR_SRC_MAC_ADDRESS, MAC, true, true),
        F("dst_mac", SAI_MIRROR_SESSION_ATTR_DST_MAC_ADDRESS, MAC, true, true),
        F("ttl", SAI_MIRROR_SESSION_ATTR_TTL, U8, true, true),
        F("tos", SAI_MIRROR_SESSION_ATTR_TOS, U8, true, true)};
    if (k == "vlan") return {F("vlan_id", SAI_VLAN_ATTR_VLAN_ID, U16, false, true)};
    if (k == "bridge_port") return {F("port", SAI_BRIDGE_PORT_ATTR_PORT_ID, OID, false, true), F("bridge", SAI_BRIDGE_PORT_ATTR_BRIDGE_ID, OID, false, false), F("admin", SAI_BRIDGE_PORT_ATTR_ADMIN_STATE, BOOL, true, false), F("learning", SAI_BRIDGE_PORT_ATTR_FDB_LEARNING_MODE, LEARNING, true, false)};
    if (k == "vlan_member") return {F("vlan", SAI_VLAN_MEMBER_ATTR_VLAN_ID, OID, false, true), F("bridge_port", SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID, OID, false, true), F("tagging", SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE, TAGGING, true, true)};
    if (k == "virtual_router") return {F("ipv4", SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V4_STATE, BOOL, true, false), F("ipv6", SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V6_STATE, BOOL, true, false)};
    if (k == "router_interface") return {F("virtual_router", SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID, OID, false, true), F("port", SAI_ROUTER_INTERFACE_ATTR_PORT_ID, OID, false, false), F("vlan", SAI_ROUTER_INTERFACE_ATTR_VLAN_ID, OID, false, false), F("src_mac", SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS, MAC, true, false), F("mtu", SAI_ROUTER_INTERFACE_ATTR_MTU, U32, true, false), F("ipv4", SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE, BOOL, true, false), F("ipv6", SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE, BOOL, true, false)};
    if (k == "next_hop") return {F("router_interface", SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID, OID, false, true), F("ip", SAI_NEXT_HOP_ATTR_IP, IP, false, true)};
    if (k == "neighbor") return {F("mac", SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS, MAC, true, true)};
    if (k == "route") return {F("next_hop", SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID, NULL_OID, true, true), F("action", SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION, ROUTE_ACTION, true, false)};
    if (k == "acl_table") return {F("stage", SAI_ACL_TABLE_ATTR_ACL_STAGE, STAGE, false, true), F("src_mac_enabled", SAI_ACL_TABLE_ATTR_FIELD_SRC_MAC, BOOL, false, false), F("l4_dst_port_enabled", SAI_ACL_TABLE_ATTR_FIELD_L4_DST_PORT, BOOL, false, false)};
    if (k == "acl_entry") return {F("table", SAI_ACL_ENTRY_ATTR_TABLE_ID, OID, false, true), F("priority", SAI_ACL_ENTRY_ATTR_PRIORITY, U32, true, true), F("enable", SAI_ACL_ENTRY_ATTR_ADMIN_STATE, BOOL, true, false), F("action", SAI_ACL_ENTRY_ATTR_ACTION_PACKET_ACTION, ACL_ACTION, true, false), F("tam_int", SAI_ACL_ENTRY_ATTR_ACTION_TAM_INT_OBJECT, TAM_INT_ACTION, true, false)};
    if (k == "acl_group") return {F("stage", SAI_ACL_TABLE_GROUP_ATTR_ACL_STAGE, STAGE, false, true)};
    if (k == "acl_group_member") return {F("group", SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_GROUP_ID, OID, false, true), F("table", SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_ID, OID, false, true), F("priority", SAI_ACL_TABLE_GROUP_MEMBER_ATTR_PRIORITY, U32, false, true)};
    // No TAM field is required here: the SAI's mandatory-attribute refusal is
    // the observation, so omitted fields are neither defaulted nor pre-rejected.
    if (k == "tam_report") return {F("type", SAI_TAM_REPORT_ATTR_TYPE, TAM_REPORT_TYPE, false, false)};
    if (k == "tam_int") return {
        F("type", SAI_TAM_INT_ATTR_TYPE, TAM_INT_TYPE, false, false),
        F("device_id", SAI_TAM_INT_ATTR_DEVICE_ID, U32, false, false),
        F("int_presence_type", SAI_TAM_INT_ATTR_INT_PRESENCE_TYPE, TAM_INT_PRESENCE, false, false),
        F("int_presence_l3_protocol", SAI_TAM_INT_ATTR_INT_PRESENCE_L3_PROTOCOL, U8, false, false),
        F("inline", SAI_TAM_INT_ATTR_INLINE, BOOL, false, false),
        F("report", SAI_TAM_INT_ATTR_REPORT_ID, OID, false, false),
        F("extensions_report", TAM_INT_EXTENSIONS_REPORT_ID, OID, false, false)};
    if (k == "fdb") return {F("bridge_port", SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID, OID, false, false), F("type", SAI_FDB_ENTRY_ATTR_TYPE, INT, false, false)};
    if (k == "switch") return {F("default_vlan", SAI_SWITCH_ATTR_DEFAULT_VLAN_ID, OID, false, false), F("default_virtual_router", SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID, OID, false, false), F("default_bridge", SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID, OID, false, false), F("src_mac", SAI_SWITCH_ATTR_SRC_MAC_ADDRESS, MAC, false, false)};
    return {};
#undef F
}
int32_t choice(const std::string& s, const char* a, int32_t av, const char* b, int32_t bv) {
    if (s == a) return av;
    if (s == b) return bv;
    invalid("expected " + std::string(a) + "/" + b + ": " + s);
}
sai_attribute_t encode(const Field& f, const std::string& s) {
    sai_attribute_t a{}; a.id = f.id;
    switch (f.type) {
    case BOOL: a.value.booldata = boolean(s); break;
    case U8: a.value.u8 = number(s, 255); break;
    case U16: a.value.u16 = number(s, 4094); if (!a.value.u16) invalid("VLAN ID/PVID must be 1..4094"); break;
    case U32: a.value.u32 = number(s, UINT32_MAX); if ((std::string(f.name) == "mtu" || std::string(f.name) == "speed") && !a.value.u32) invalid("MTU/speed must be positive"); break;
    case OID: case NULL_OID: a.value.oid = oid(s, f.type == NULL_OID); break;
    case MAC: mac(s, a.value.mac); break;
    case IP: case IPV4:
        a.value.ipaddr = ip(s);
        if (f.type == IPV4 && a.value.ipaddr.addr_family != SAI_IP_ADDR_FAMILY_IPV4) invalid("mirror session requires IPv4");
        break;
    case STAGE: a.value.s32 = choice(s, "ingress", SAI_ACL_STAGE_INGRESS, "egress", SAI_ACL_STAGE_EGRESS); break;
    case LEARNING: a.value.s32 = choice(s, "hardware", SAI_BRIDGE_PORT_FDB_LEARNING_MODE_HW, "disable", SAI_BRIDGE_PORT_FDB_LEARNING_MODE_DISABLE); break;
    case TAGGING: a.value.s32 = choice(s, "tagged", SAI_VLAN_TAGGING_MODE_TAGGED, "untagged", SAI_VLAN_TAGGING_MODE_UNTAGGED); break;
    case ROUTE_ACTION: a.value.s32 = choice(s, "forward", SAI_PACKET_ACTION_FORWARD, "drop", SAI_PACKET_ACTION_DROP); break;
    case ACL_ACTION: a.value.aclaction.enable = true; a.value.aclaction.parameter.s32 = choice(s, "permit", SAI_PACKET_ACTION_FORWARD, "deny", SAI_PACKET_ACTION_DROP); break;
    case MATCH4: case MATCH6: {
        auto p = prefix(s); if ((p.addr_family == SAI_IP_ADDR_FAMILY_IPV4) != (f.type == MATCH4)) invalid("ACL match address family disagrees with table");
        a.value.aclfield.enable = true;
        if (f.type == MATCH4) { a.value.aclfield.data.ip4 = p.addr.ip4; a.value.aclfield.mask.ip4 = p.mask.ip4; }
        else { std::memcpy(a.value.aclfield.data.ip6, p.addr.ip6, 16); std::memcpy(a.value.aclfield.mask.ip6, p.mask.ip6, 16); }
        break;
    }
    case MATCH_MAC:
        a.value.aclfield.enable = true; mac(s, a.value.aclfield.data.mac);
        std::memset(a.value.aclfield.mask.mac, 255, 6); break;
    case L4_PORT:
        a.value.aclfield.enable = true; a.value.aclfield.data.u16 = number(s, 65535);
        a.value.aclfield.mask.u16 = 65535; break;
    case PROTOCOL: a.value.aclfield.enable = true; a.value.aclfield.data.u8 = number(s, 255); a.value.aclfield.mask.u8 = 255; break;
    case TAM_REPORT_TYPE: case TAM_INT_TYPE: case TAM_INT_PRESENCE: a.value.s32 = symbol(f.type, s); break;
    case TAM_INT_ACTION: a.value.aclaction.enable = true; a.value.aclaction.parameter.oid = oid(s); break;
    default: invalid("read-only attribute: " + std::string(f.name));
    }
    return a;
}
std::string decode(const Field& f, const sai_attribute_t& a) {
    switch (f.type) {
    case BOOL: return boolean(a.value.booldata);
    case U8: return std::to_string(a.value.u8);
    case U16: return std::to_string(a.value.u16);
    case U32: return std::to_string(a.value.u32);
    case OID: case NULL_OID: return hex(a.value.oid);
    case MAC: return mactext(a.value.mac);
    case IPV4:
        if (a.value.ipaddr.addr_family != SAI_IP_ADDR_FAMILY_IPV4) fail(SAI_STATUS_NOT_SUPPORTED, "only IPv4 mirror sessions are supported");
        return iptext(a.value.ipaddr);
    case IP: return iptext(a.value.ipaddr);
    case INT: return std::to_string(a.value.s32);
    case STAGE: if (a.value.s32 == SAI_ACL_STAGE_INGRESS) return "ingress"; if (a.value.s32 == SAI_ACL_STAGE_EGRESS) return "egress"; break;
    case LEARNING: if (a.value.s32 == SAI_BRIDGE_PORT_FDB_LEARNING_MODE_HW) return "hardware"; if (a.value.s32 == SAI_BRIDGE_PORT_FDB_LEARNING_MODE_DISABLE) return "disable"; break;
    case TAGGING: if (a.value.s32 == SAI_VLAN_TAGGING_MODE_TAGGED) return "tagged"; if (a.value.s32 == SAI_VLAN_TAGGING_MODE_UNTAGGED) return "untagged"; break;
    case ROUTE_ACTION: if (a.value.s32 == SAI_PACKET_ACTION_FORWARD) return "forward"; if (a.value.s32 == SAI_PACKET_ACTION_DROP) return "drop"; break;
    case ACL_ACTION:
        if (!a.value.aclaction.enable) return "disabled";
        if (a.value.aclaction.parameter.s32 == SAI_PACKET_ACTION_FORWARD) return "permit";
        if (a.value.aclaction.parameter.s32 == SAI_PACKET_ACTION_DROP) return "deny";
        return std::to_string(a.value.aclaction.parameter.s32);
    case MATCH4: case MATCH6: {
        sai_ip_prefix_t p{}; p.addr_family = f.type == MATCH4 ? SAI_IP_ADDR_FAMILY_IPV4 : SAI_IP_ADDR_FAMILY_IPV6;
        if (f.type == MATCH4) { p.addr.ip4 = a.value.aclfield.data.ip4; p.mask.ip4 = a.value.aclfield.mask.ip4; }
        else { std::memcpy(p.addr.ip6, a.value.aclfield.data.ip6, 16); std::memcpy(p.mask.ip6, a.value.aclfield.mask.ip6, 16); }
        return prefixtext(p);
    }
    case MATCH_MAC:
        for (auto byte : a.value.aclfield.mask.mac) if (byte != 255) fail(SAI_STATUS_NOT_SUPPORTED, "existing ACL src_mac uses non-exact mask");
        return mactext(a.value.aclfield.data.mac);
    case L4_PORT:
        if (a.value.aclfield.mask.u16 != 65535) fail(SAI_STATUS_NOT_SUPPORTED, "existing ACL l4_dst_port uses non-exact mask");
        return std::to_string(a.value.aclfield.data.u16);
    case PROTOCOL:
        if (a.value.aclfield.mask.u8 != 255) fail(SAI_STATUS_NOT_SUPPORTED, "existing ACL protocol uses non-exact mask; outside bounded u8 protocol match");
        return std::to_string(a.value.aclfield.data.u8);
    case TAM_REPORT_TYPE: case TAM_INT_TYPE: case TAM_INT_PRESENCE: return symbolname(f.type, a.value.s32);
    case TAM_INT_ACTION: return a.value.aclaction.enable ? hex(a.value.aclaction.parameter.oid) : "disabled";
    }
    // Additional enum values on existing objects are observations, not writable symbols.
    return std::to_string(a.value.s32);
}
struct Family {
    bool v4; bool v6; bool src; bool dst; bool protocol; bool mac; bool l4;
    bool mac_only() const { return !v4 && !v6 && mac && !l4; }
};
Family tablefamily(const Key& k) {
    bool s4 = read("acl_table", k, SAI_ACL_TABLE_ATTR_FIELD_SRC_IP).value.booldata;
    bool d4 = read("acl_table", k, SAI_ACL_TABLE_ATTR_FIELD_DST_IP).value.booldata;
    bool s6 = read("acl_table", k, SAI_ACL_TABLE_ATTR_FIELD_SRC_IPV6).value.booldata;
    bool d6 = read("acl_table", k, SAI_ACL_TABLE_ATTR_FIELD_DST_IPV6).value.booldata;
    bool p4 = read("acl_table", k, SAI_ACL_TABLE_ATTR_FIELD_IP_PROTOCOL).value.booldata;
    bool p6 = read("acl_table", k, SAI_ACL_TABLE_ATTR_FIELD_IPV6_NEXT_HEADER).value.booldata;
    bool mac = read("acl_table", k, SAI_ACL_TABLE_ATTR_FIELD_SRC_MAC).value.booldata;
    bool l4 = read("acl_table", k, SAI_ACL_TABLE_ATTR_FIELD_L4_DST_PORT).value.booldata;
    return {s4 || d4 || p4, s6 || d6 || p6, s4 || s6, d4 || d6, p4 || p6, mac, l4};
}
std::vector<Field> matchfields(const Family& f) {
    if (f.v4 == f.v6 && !f.mac_only()) fail(SAI_STATUS_NOT_SUPPORTED, "ACL table must enable a single IPv4/IPv6 family or MAC-only matching for bounded entry management");
    std::vector<Field> fs;
    if (f.src) fs.push_back({"src", f.v4 ? SAI_ACL_ENTRY_ATTR_FIELD_SRC_IP : SAI_ACL_ENTRY_ATTR_FIELD_SRC_IPV6, f.v4 ? MATCH4 : MATCH6, true, false});
    if (f.dst) fs.push_back({"dst", f.v4 ? SAI_ACL_ENTRY_ATTR_FIELD_DST_IP : SAI_ACL_ENTRY_ATTR_FIELD_DST_IPV6, f.v4 ? MATCH4 : MATCH6, true, false});
    if (f.protocol) fs.push_back({"protocol", f.v4 ? SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL : SAI_ACL_ENTRY_ATTR_FIELD_IPV6_NEXT_HEADER, PROTOCOL, true, false});
    if (f.mac) fs.push_back({"src_mac", SAI_ACL_ENTRY_ATTR_FIELD_SRC_MAC, MATCH_MAC, true, false});
    if (f.l4) fs.push_back({"l4_dst_port", SAI_ACL_ENTRY_ATTR_FIELD_L4_DST_PORT, L4_PORT, true, false});
    return fs;
}
// Reject other mirror profiles before reading conditional fields or updating them.
void mirror_profile(const Key& k, Attrs* out = nullptr) {
    auto type = read("mirror_session", k, SAI_MIRROR_SESSION_ATTR_TYPE).value.s32;
    if (type != SAI_MIRROR_SESSION_TYPE_ENHANCED_REMOTE) fail(SAI_STATUS_NOT_SUPPORTED, "only enhanced_remote mirror sessions are supported");
    auto encap = read("mirror_session", k, SAI_MIRROR_SESSION_ATTR_ERSPAN_ENCAPSULATION_TYPE).value.s32;
    auto version = read("mirror_session", k, SAI_MIRROR_SESSION_ATTR_IPHDR_VERSION).value.u8;
    auto gre = read("mirror_session", k, SAI_MIRROR_SESSION_ATTR_GRE_PROTOCOL_TYPE).value.u16;
    auto vlan = read("mirror_session", k, SAI_MIRROR_SESSION_ATTR_VLAN_HEADER_VALID).value.booldata;
    auto ports = read("mirror_session", k, SAI_MIRROR_SESSION_ATTR_MONITOR_PORTLIST_VALID).value.booldata;
    if (encap != SAI_ERSPAN_ENCAPSULATION_TYPE_MIRROR_L3_GRE_TUNNEL || version != 4 || gre != 0x88be || vlan || ports)
        fail(SAI_STATUS_NOT_SUPPORTED, "mirror session is outside bounded IPv4 L3 GRE profile");
    if (out) {
        (*out)["type"] = "enhanced_remote"; (*out)["encap_type"] = "l3_gre";
        (*out)["ip_version"] = std::to_string(version); (*out)["gre_protocol"] = std::to_string(gre);
        (*out)["vlan_header_valid"] = boolean(vlan); (*out)["monitor_portlist_valid"] = boolean(ports);
    }
}
// Reads an object's actual SAI state. A writable attribute whose getter is
// unsupported (e.g. SONiC's libsaivs for attributes left at their defaults) is
// reported as "unavailable.<name>" instead of failing the whole object, unless
// the current mutation wrote it: what was written must be read back. Create-only
// attributes identify the object and must always be readable.
sai_tui::Object observe(uint64_t sw, const std::string& kind, const Key& k, const std::set<std::string>& written = {}) {
    sai_tui::Object out; out.kind = kind; out.key = k.text;
    auto fs = fields(kind);
    if (kind == "mirror_session") mirror_profile(k, &out.attributes);
    // Some SDK member getters merely decode the OID, even after deletion.
    // Read the parent's actual MEMBER_LIST before treating the key as live.
    if (kind == "acl_group_member") {
        auto group = read(kind, k, SAI_ACL_TABLE_GROUP_MEMBER_ATTR_ACL_TABLE_GROUP_ID).value.oid;
        auto members = list("acl_group", key(sw, "acl_group", hex(group)), SAI_ACL_TABLE_GROUP_ATTR_MEMBER_LIST);
        if (std::find(members.begin(), members.end(), k.id) == members.end())
            fail(SAI_STATUS_ITEM_NOT_FOUND, "ACL group member absent from actual parent MEMBER_LIST");
    }
    int32_t type = -1;
    if (kind == "router_interface") { type = read(kind, k, SAI_ROUTER_INTERFACE_ATTR_TYPE).value.s32; out.attributes["type"] = std::to_string(type); }
    if (kind == "bridge_port") {
        type = read(kind, k, SAI_BRIDGE_PORT_ATTR_TYPE).value.s32;
        out.attributes["type"] = std::to_string(type);
        if (type == SAI_BRIDGE_PORT_TYPE_PORT) {
            auto parent = read("switch", key(sw, "switch", hex(sw)), SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID).value.oid;
            auto ports = list("bridge", key(sw, "bridge", hex(parent)), SAI_BRIDGE_ATTR_PORT_LIST);
            if (std::find(ports.begin(), ports.end(), k.id) == ports.end())
                fail(SAI_STATUS_ITEM_NOT_FOUND, "bridge port absent from actual parent PORT_LIST");
        }
    }
    if (kind == "next_hop") {
        type = read(kind, k, SAI_NEXT_HOP_ATTR_TYPE).value.s32; out.attributes["type"] = std::to_string(type);
        if (type != SAI_NEXT_HOP_TYPE_IP) fail(SAI_STATUS_NOT_SUPPORTED, "only IP next hops are supported");
    }
    unsigned readable = 0, unavailable = 0;
    std::optional<sai_tui::RpcError> first_unavailable;
    for (auto& f : fs) {
        std::string name = f.name;
        if (kind == "acl_table" && (name == "src_mac_enabled" || name == "l4_dst_port_enabled")) continue; // Read once with family below.
        if (kind == "router_interface" && ((name == "port" && type != SAI_ROUTER_INTERFACE_TYPE_PORT) || (name == "vlan" && type != SAI_ROUTER_INTERFACE_TYPE_VLAN) || (name == "src_mac" && type == SAI_ROUTER_INTERFACE_TYPE_LOOPBACK))) continue;
        if (kind == "bridge_port" && name == "port" && type != SAI_BRIDGE_PORT_TYPE_PORT && type != SAI_BRIDGE_PORT_TYPE_SUB_PORT) continue;
        if (kind == "bridge_port" && name == "bridge" && (type == SAI_BRIDGE_PORT_TYPE_PORT || type == SAI_BRIDGE_PORT_TYPE_1Q_ROUTER)) continue;
        sai_attribute_t value;
        try {
            value = read(kind, k, f.id);
        } catch (const sai_tui::RpcError& e) {
            const bool unsupported = e.status == SAI_STATUS_NOT_SUPPORTED ||
                e.status == SAI_STATUS_NOT_IMPLEMENTED ||
                SAI_STATUS_IS_ATTR_NOT_IMPLEMENTED(e.status) ||
                SAI_STATUS_IS_ATTR_NOT_SUPPORTED(e.status);
            // Some SDKs implement port binding writes but not their getters; those
            // stay unavailable even after a write (the client reports the mismatch).
            const bool port_binding = kind == "port" && (name == "ingress_acl" || name == "egress_acl" || name == "drop_tagged" || name == "drop_untagged");
            if (optional_read(kind, name) ? written.count(name) != 0 : !unsupported || (!port_binding && (!f.writable || written.count(name)))) throw;
            if (!unavailable) first_unavailable = e;
            ++unavailable;
            out.attributes["unavailable." + name] = std::string(unsupported ? "SAI getter unsupported" : "SAI getter failed") + ", status " + std::to_string(e.status);
            continue;
        }
        // A readable but unsupported value (e.g. an IPv6 session) is an error.
        out.attributes[name] = decode(f, value);
        ++readable;
    }
    // Nothing readable is no evidence that the object exists.
    if (unavailable && !readable) throw *first_unavailable;
    if (kind == "neighbor") { out.attributes["router_interface"] = hex(k.neighbor.rif_id); out.attributes["ip"] = iptext(k.neighbor.ip_address); }
    if (kind == "route") { out.attributes["virtual_router"] = hex(k.route.vr_id); out.attributes["prefix"] = prefixtext(k.route.destination); }
    if (kind == "fdb") { out.attributes["vlan"] = hex(k.fdb.bv_id); out.attributes["mac"] = mactext(k.fdb.mac_address); }
    if (kind == "vlan") out.attributes["members"] = oidlist(list(kind, k, SAI_VLAN_ATTR_MEMBER_LIST));
    if (kind == "bridge") { out.attributes["type"] = std::to_string(read(kind, k, SAI_BRIDGE_ATTR_TYPE).value.s32); out.attributes["ports"] = oidlist(list(kind, k, SAI_BRIDGE_ATTR_PORT_LIST)); }
    if (kind == "bridge_port" && (type == SAI_BRIDGE_PORT_TYPE_PORT || type == SAI_BRIDGE_PORT_TYPE_1Q_ROUTER))
        out.attributes["bridge"] = hex(read("switch", key(sw, "switch", hex(sw)), SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID).value.oid);
    if (kind == "bridge_port" && type == SAI_BRIDGE_PORT_TYPE_1D_ROUTER) out.attributes["router_interface"] = hex(read(kind, k, SAI_BRIDGE_PORT_ATTR_RIF_ID).value.oid);
    if (kind == "port") {
        try {
            out.attributes["egress_mirror_sessions"] = oidlist(list(kind, k, SAI_PORT_ATTR_EGRESS_MIRROR_SESSION));
        } catch (const sai_tui::RpcError& e) {
            const bool unsupported = e.status == SAI_STATUS_NOT_SUPPORTED ||
                e.status == SAI_STATUS_NOT_IMPLEMENTED || SAI_STATUS_IS_ATTR_NOT_IMPLEMENTED(e.status) ||
                SAI_STATUS_IS_ATTR_NOT_SUPPORTED(e.status);
            if (!unsupported) throw;
            // Optional new feature must not hide all ports on an older SDK.
            // Missing binding is NOT an empty list or a successful verification.
            out.attributes["unavailable.egress_mirror_sessions"] = "SAI getter unsupported, status " + std::to_string(e.status);
        }
        auto lanes = getlist<uint32_t>(kind, k, SAI_PORT_ATTR_HW_LANE_LIST, &sai_attribute_value_t::u32list, "lane list");
        std::string text; for (auto n : lanes) { if (!text.empty()) text += ','; text += std::to_string(n); } out.attributes["lanes"] = text;
    }
    if (kind == "acl_table") {
        auto f = tablefamily(k); out.attributes["family"] = f.v4 && !f.v6 ? "ipv4" : f.v6 && !f.v4 ? "ipv6" : f.mac_only() ? "mac" : "mixed-or-unspecified";
        out.attributes["src_enabled"] = boolean(f.src); out.attributes["dst_enabled"] = boolean(f.dst); out.attributes["protocol_enabled"] = boolean(f.protocol);
        out.attributes["src_mac_enabled"] = boolean(f.mac); out.attributes["l4_dst_port_enabled"] = boolean(f.l4);
        if (f.v4 && !f.v6 && !f.src && !f.dst && f.protocol && !f.mac && !f.l4) out.attributes["family"] = "ip_protocol";
        // Written lists must read back; otherwise a failing getter is reported, not guessed.
        const std::tuple<const char*, sai_attr_id_t, const std::vector<Symbol>*> lists[] = {
            {"bind_point", SAI_ACL_TABLE_ATTR_ACL_BIND_POINT_TYPE_LIST, &bind_points},
            {"actions", SAI_ACL_TABLE_ATTR_ACL_ACTION_TYPE_LIST, &action_types}};
        for (const auto& l : lists) {
            try { out.attributes[std::get<0>(l)] = symbollisttext(*std::get<2>(l), getlist<int32_t>(kind, k, std::get<1>(l), &sai_attribute_value_t::s32list, "list")); }
            catch (const sai_tui::RpcError& e) {
                if (written.count(std::get<0>(l))) throw;
                out.attributes[std::string("unavailable.") + std::get<0>(l)] = "SAI getter failed, status " + std::to_string(e.status);
            }
        }
    }
    if (kind == "acl_group") {
        out.attributes["type"] = std::to_string(read(kind, k, SAI_ACL_TABLE_GROUP_ATTR_TYPE).value.s32);
        out.attributes["members"] = oidlist(list(kind, k, SAI_ACL_TABLE_GROUP_ATTR_MEMBER_LIST));
    }
    if (kind == "acl_entry") {
        auto table = key(sw, "acl_table", out.attributes.at("table"));
        for (const auto& f : matchfields(tablefamily(table))) {
            auto a = read(kind, k, f.id);
            // Disabled fields are omitted, not represented as a fabricated /0 or protocol 0.
            if (a.value.aclfield.enable) out.attributes[f.name] = decode(f, a);
        }
        if (out.attributes.count("l4_dst_port") && (!out.attributes.count("protocol") || out.attributes.at("protocol") != "6"))
            fail(SAI_STATUS_NOT_SUPPORTED, "bounded l4_dst_port requires exact TCP protocol 6");
    }
    return out;
}
void mutablekind(const std::string& k, bool creating) {
    kindcheck(k);
    if (k == "switch" || k == "bridge" || k == "fdb" || (creating && k == "port")) fail(SAI_STATUS_NOT_SUPPORTED, k + " is read-only/existing-only");
}
// Validate every requested value before any SAI operation. ACL table compatibility is
// checked only after this syntax pass, and always before the first mutation.
std::vector<sai_attribute_t> prepare(uint64_t sw, const std::string& kind, const Attrs& input, bool creating, const Key& k) {
    mutablekind(kind, creating);
    if (!creating && input.empty()) invalid("empty update");
    auto fs = fields(kind);
    std::map<std::string, Field> allowed;
    for (auto& f : fs) allowed.emplace(f.name, f);
    std::set<std::string> special;
    if (kind == "neighbor") special = {"router_interface", "ip"};
    if (kind == "route") special = {"virtual_router", "prefix"};
    if (kind == "acl_table") special = {"family", "bind_point", "actions"};
    if (kind == "acl_entry") special = {"src", "dst", "protocol", "src_mac", "l4_dst_port"};
    if (kind == "port") special = {"egress_mirror_sessions"};
    std::vector<sai_attribute_t> attrs;
    for (const auto& kv : input) {
        auto it = allowed.find(kv.first);
        if (it != allowed.end()) {
            if (!creating && !it->second.writable) invalid(kv.first + " is immutable/read-only; replace the object");
            // Port read-only attributes must never be accepted on creation either.
            if (kind == "port" && !it->second.writable) invalid("read-only port attribute: " + kv.first);
            attrs.push_back(encode(it->second, kv.second));
        } else if (special.count(kv.first)) {
            if (!creating && kind != "acl_entry" && kind != "port") invalid(kv.first + " is immutable; replace the object");
            if (kv.first == "router_interface" || kv.first == "virtual_router") oid(kv.second);
            else if (kv.first == "ip") ip(kv.second);
            else if (kv.first == "prefix" || kv.first == "src" || kv.first == "dst") prefix(kv.second);
            else if (kv.first == "protocol") number(kv.second, 255);
            else if (kv.first == "src_mac") { uint8_t bytes[6]; mac(kv.second, bytes); }
            else if (kv.first == "l4_dst_port") number(kv.second, 65535);
            else if (kv.first == "egress_mirror_sessions") parse_oidlist(kv.second);
            else if (kv.first == "family" && kv.second != "ipv4" && kv.second != "ipv6" && kv.second != "mac" && kv.second != "ip_protocol") invalid("family must be ipv4/ipv6/mac/ip_protocol");
            else if (kv.first == "bind_point") { if (symbollist(bind_points, kv.second, "bind point").size() != 1) invalid("bind_point takes exactly one of port/switch"); }
            else if (kv.first == "actions") symbollist(action_types, kv.second, "ACL action type");
        } else invalid("unknown attribute for " + kind + ": " + kv.first);
    }
    if (creating) {
        for (auto& f : fs) if (f.required && !input.count(f.name)) invalid("missing required attribute: " + std::string(f.name));
        if (kind == "neighbor" && (!input.count("router_interface") || !input.count("ip"))) invalid("neighbor requires router_interface and ip");
        if (kind == "route" && (!input.count("virtual_router") || !input.count("prefix"))) invalid("route requires virtual_router and prefix");
        if (kind == "acl_table" && !input.count("family")) invalid("acl_table requires family");
        if (kind == "router_interface" && input.count("port") + input.count("vlan") != 1) invalid("router_interface requires exactly one port or vlan");
        if (kind == "acl_entry" && !input.count("action") && !input.count("tam_int")) invalid("acl_entry requires action, tam_int or both");
    }
    if (kind == "acl_table" && creating && input.at("family") == "ip_protocol" && (input.count("src_mac_enabled") || input.count("l4_dst_port_enabled")))
        invalid("ip_protocol family matches the IPv4 protocol only");
    if (kind == "acl_table" && creating && input.at("family") == "mac") {
        if (input.count("src_mac_enabled") && !boolean(input.at("src_mac_enabled"))) invalid("MAC family requires src_mac_enabled=true");
        if (input.count("l4_dst_port_enabled") && boolean(input.at("l4_dst_port_enabled"))) invalid("MAC family does not support TCP port matching");
    }
    if (kind == "acl_entry" && input.count("l4_dst_port") &&
        ((input.count("protocol") && number(input.at("protocol"), 255) != 6) || (creating && !input.count("protocol"))))
        invalid("l4_dst_port requires explicit TCP protocol=6 on create, or existing TCP protocol on set");
    auto add32 = [&](sai_attr_id_t id, int32_t v) { sai_attribute_t a{}; a.id = id; a.value.s32 = v; attrs.push_back(a); };
    auto addbool = [&](sai_attr_id_t id, bool v) { sai_attribute_t a{}; a.id = id; a.value.booldata = v; attrs.push_back(a); };
    if (creating) {
        if (kind == "bridge_port") {
            add32(SAI_BRIDGE_PORT_ATTR_TYPE, SAI_BRIDGE_PORT_TYPE_PORT);
            if (!input.count("admin")) addbool(SAI_BRIDGE_PORT_ATTR_ADMIN_STATE, true);
        }
        if (kind == "virtual_router") {
            if (!input.count("ipv4")) addbool(SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V4_STATE, true);
            if (!input.count("ipv6")) addbool(SAI_VIRTUAL_ROUTER_ATTR_ADMIN_V6_STATE, true);
        }
        if (kind == "router_interface") add32(SAI_ROUTER_INTERFACE_ATTR_TYPE, input.count("port") ? SAI_ROUTER_INTERFACE_TYPE_PORT : SAI_ROUTER_INTERFACE_TYPE_VLAN);
        if (kind == "next_hop") add32(SAI_NEXT_HOP_ATTR_TYPE, SAI_NEXT_HOP_TYPE_IP);
        if (kind == "route" && !input.count("action")) add32(SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION, SAI_PACKET_ACTION_FORWARD);
        if (kind == "mirror_session") {
            add32(SAI_MIRROR_SESSION_ATTR_TYPE, SAI_MIRROR_SESSION_TYPE_ENHANCED_REMOTE);
            add32(SAI_MIRROR_SESSION_ATTR_ERSPAN_ENCAPSULATION_TYPE, SAI_ERSPAN_ENCAPSULATION_TYPE_MIRROR_L3_GRE_TUNNEL);
            sai_attribute_t a{}; a.id = SAI_MIRROR_SESSION_ATTR_IPHDR_VERSION; a.value.u8 = 4; attrs.push_back(a);
            a = {}; a.id = SAI_MIRROR_SESSION_ATTR_GRE_PROTOCOL_TYPE; a.value.u16 = 0x88be; attrs.push_back(a);
            addbool(SAI_MIRROR_SESSION_ATTR_VLAN_HEADER_VALID, false);
            addbool(SAI_MIRROR_SESSION_ATTR_MONITOR_PORTLIST_VALID, false);
        }
        if (kind == "acl_table") {
            if (input.at("family") == "mac") {
                if (!input.count("src_mac_enabled")) addbool(SAI_ACL_TABLE_ATTR_FIELD_SRC_MAC, true);
            } else if (input.at("family") == "ip_protocol") {
                addbool(SAI_ACL_TABLE_ATTR_FIELD_IP_PROTOCOL, true);
            } else {
                bool v4 = input.at("family") == "ipv4";
                addbool(v4 ? SAI_ACL_TABLE_ATTR_FIELD_SRC_IP : SAI_ACL_TABLE_ATTR_FIELD_SRC_IPV6, true);
                addbool(v4 ? SAI_ACL_TABLE_ATTR_FIELD_DST_IP : SAI_ACL_TABLE_ATTR_FIELD_DST_IPV6, true);
                addbool(v4 ? SAI_ACL_TABLE_ATTR_FIELD_IP_PROTOCOL : SAI_ACL_TABLE_ATTR_FIELD_IPV6_NEXT_HEADER, true);
            }
        }
        if (kind == "acl_group") add32(SAI_ACL_TABLE_GROUP_ATTR_TYPE, SAI_ACL_TABLE_GROUP_TYPE_PARALLEL);
        if (kind == "acl_entry" && !input.count("enable")) addbool(SAI_ACL_ENTRY_ATTR_ADMIN_STATE, true);
    }
    if (creating && kind == "bridge_port" && input.count("bridge")) {
        auto default_bridge = read("switch", key(sw, "switch", hex(sw)), SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID).value.oid;
        if (oid(input.at("bridge")) != default_bridge)
            fail(SAI_STATUS_NOT_SUPPORTED, "bounded PORT bridge ports belong to default 1Q bridge; other bridge types require a different API");
        attrs.erase(std::remove_if(attrs.begin(), attrs.end(), [](const sai_attribute_t& a) { return a.id == SAI_BRIDGE_PORT_ATTR_BRIDGE_ID; }), attrs.end());
    }
    if (!creating && kind == "mirror_session") mirror_profile(k);
    if (kind == "acl_entry") {
        sai_object_id_t table = creating ? oid(input.at("table")) : read(kind, k, SAI_ACL_ENTRY_ATTR_TABLE_ID).value.oid;
        auto family = tablefamily(key(sw, "acl_table", hex(table)));
        auto mf = matchfields(family);
        for (const char* name : {"src", "dst", "protocol", "src_mac", "l4_dst_port"}) {
            auto it = input.find(name); if (it == input.end()) continue;
            auto f = std::find_if(mf.begin(), mf.end(), [&](const Field& f) { return std::string(f.name) == name; });
            if (f == mf.end()) fail(SAI_STATUS_NOT_SUPPORTED, std::string("ACL table does not support ") + name);
            attrs.push_back(encode(*f, it->second));
        }
        // Do not permit an update to turn a TCP-port entry into an unqualified
        // transport-port match. Validate effective state before the first write.
        if (!creating && family.l4 && (input.count("l4_dst_port") || input.count("protocol"))) {
            bool port_enabled = input.count("l4_dst_port") || read(kind, k, SAI_ACL_ENTRY_ATTR_FIELD_L4_DST_PORT).value.aclfield.enable;
            if (port_enabled) {
                if (input.count("protocol")) {
                    if (number(input.at("protocol"), 255) != 6) invalid("l4_dst_port requires TCP protocol=6");
                } else {
                    auto p = read(kind, k, family.v4 ? SAI_ACL_ENTRY_ATTR_FIELD_IP_PROTOCOL : SAI_ACL_ENTRY_ATTR_FIELD_IPV6_NEXT_HEADER).value.aclfield;
                    if (!p.enable || p.mask.u8 != 255 || p.data.u8 != 6) invalid("l4_dst_port requires existing exact TCP protocol=6");
                }
            }
        }
    }
    return attrs;
}
sai_status_t rawcreate(uint64_t sw, const std::string& kind, Key& k, std::vector<sai_attribute_t>& attrs) {
    auto n = static_cast<uint32_t>(attrs.size()); auto a = attrs.data();
    if (kind == "neighbor") { auto p = api<sai_neighbor_api_t>(SAI_API_NEIGHBOR); return p->create_neighbor_entry ? p->create_neighbor_entry(&k.neighbor, n, a) : SAI_STATUS_NOT_SUPPORTED; }
    if (kind == "route") { auto p = api<sai_route_api_t>(SAI_API_ROUTE); return p->create_route_entry ? p->create_route_entry(&k.route, n, a) : SAI_STATUS_NOT_SUPPORTED; }
    auto o = ops(kind); return o.create ? o.create(&k.id, sw, n, a) : SAI_STATUS_NOT_SUPPORTED;
}
sai_status_t rawset(const std::string& kind, const Key& k, const sai_attribute_t& a) {
    if (kind == "neighbor") { auto p = api<sai_neighbor_api_t>(SAI_API_NEIGHBOR); return p->set_neighbor_entry_attribute ? p->set_neighbor_entry_attribute(&k.neighbor, &a) : SAI_STATUS_NOT_SUPPORTED; }
    if (kind == "route") { auto p = api<sai_route_api_t>(SAI_API_ROUTE); return p->set_route_entry_attribute ? p->set_route_entry_attribute(&k.route, &a) : SAI_STATUS_NOT_SUPPORTED; }
    auto o = ops(kind); return o.set ? o.set(k.id, &a) : SAI_STATUS_NOT_SUPPORTED;
}
sai_status_t rawremove(const std::string& kind, const Key& k) {
    if (kind == "neighbor") { auto p = api<sai_neighbor_api_t>(SAI_API_NEIGHBOR); return p->remove_neighbor_entry ? p->remove_neighbor_entry(&k.neighbor) : SAI_STATUS_NOT_SUPPORTED; }
    if (kind == "route") { auto p = api<sai_route_api_t>(SAI_API_ROUTE); return p->remove_route_entry ? p->remove_route_entry(&k.route) : SAI_STATUS_NOT_SUPPORTED; }
    auto o = ops(kind); return o.remove ? o.remove(k.id) : SAI_STATUS_NOT_SUPPORTED;
}
std::set<std::string> names(const Attrs& attrs) {
    std::set<std::string> out;
    for (const auto& kv : attrs) out.insert(kv.first);
    return out;
}
sai_tui::Object readback(uint64_t sw, const std::string& kind, const Key& k, const std::string& op, const Attrs& written) {
    try { return observe(sw, kind, k, names(written)); }
    catch (const sai_tui::RpcError& e) { fail(e.status, op + " succeeded for " + kind + " " + k.text + "; READBACK FAILED (mutation not rolled back): " + e.message); }
}
} // namespace

bool bounded_only() noexcept { return bounded.load(); }
sai_status_t create_switch(sai_object_id_t* sw, uint32_t n, const sai_attribute_t* attrs) {
    std::lock_guard<std::mutex> lock(mutex);
    auto p = api<sai_switch_api_t>(SAI_API_SWITCH);
    return p->create_switch ? p->create_switch(sw, n, attrs) : SAI_STATUS_NOT_SUPPORTED;
}
void start_interface_addresses(sai_object_id_t sw, const interface_address::Options& options,
                               const interface_address::Sdk& sdk) {
    std::lock_guard<std::mutex> serial(operation);
    if (options.enabled) bounded.store(true);
    ipv6_opt_in = options.static_ipv6_no_dad;
    interface_address::start(sw, options, sdk, mutex);
}
void stop_interface_addresses() {
    std::lock_guard<std::mutex> serial(operation);
    interface_address::stop();
}
sai_status_t shutdown_switch(sai_object_id_t sw) {
    std::lock_guard<std::mutex> lock(mutex);
    auto p = api<sai_switch_api_t>(SAI_API_SWITCH);
    // Never clear another consumer's callback. If unsupported, keep our code
    // resident through switch removal and SDK uninitialization/quiescence.
    if (bounded.load() && p->get_switch_attribute && p->set_switch_attribute) {
        sai_attribute_t a{}; a.id = SAI_SWITCH_ATTR_PACKET_EVENT_NOTIFY;
        const auto observed = p->get_switch_attribute(sw, 1, &a);
        if (observed != SAI_STATUS_SUCCESS)
            std::fprintf(stderr, "packet callback getter failed: %d; retaining callback through SDK quiescence\n", observed);
        if (observed == SAI_STATUS_SUCCESS &&
            a.value.ptr == reinterpret_cast<sai_pointer_t>(interface_address::packet_callback())) {
            a.value.ptr = nullptr;
            auto s = p->set_switch_attribute(sw, &a);
            if (s != SAI_STATUS_SUCCESS)
                std::fprintf(stderr, "packet callback unregister failed: %d; retaining callback through SDK quiescence\n", s);
        }
    }
    auto s = p->remove_switch ? p->remove_switch(sw) : SAI_STATUS_NOT_SUPPORTED;
    if (s != SAI_STATUS_SUCCESS) return s;
    return sai_api_uninitialize();
}
sai_status_t diagnostic_shell(sai_object_id_t sw) {
    if (bounded.load()) return SAI_STATUS_NOT_SUPPORTED;
    // No SAI mutex: vendor shells block in this call until the operator exits,
    // which would stall every RPC behind it.
    auto p = api<sai_switch_api_t>(SAI_API_SWITCH);
    sai_attribute_t a{}; a.id = SAI_SWITCH_ATTR_SWITCH_SHELL_ENABLE; a.value.booldata = true;
    return p->set_switch_attribute ? p->set_switch_attribute(sw, &a) : SAI_STATUS_NOT_SUPPORTED;
}
void get(sai_tui::Object& out, uint64_t sw, const std::string& kind, const std::string& text) try {
    std::lock_guard<std::mutex> serial(operation);
    if (kind == "interface_address") { out = address_object(interface_address::get(sw, text)); return; }
    auto backend = kind == "switch" ? backend_attributes() : Attrs{};
    std::lock_guard<std::mutex> lock(mutex); kindcheck(kind); auto k = key(sw, kind, text); out = observe(sw, kind, k);
    out.attributes.insert(backend.begin(), backend.end());
} catch (const interface_address::Error& e) { fail(e.status, e.what()); }
void create(sai_tui::Object& out, uint64_t sw, const std::string& kind, const Attrs& input) try {
    std::lock_guard<std::mutex> serial(operation);
    if (kind == "interface_address") { out = address_object(interface_address::create(sw, input)); return; }
    mutation_guard();
    std::lock_guard<std::mutex> lock(mutex);
    Key k; auto attrs = prepare(sw, kind, input, true, k);
    if (kind == "neighbor") k = key(sw, kind, input.at("router_interface") + "@" + input.at("ip"));
    if (kind == "route") k = key(sw, kind, input.at("virtual_router") + "@" + input.at("prefix"));
    // Lists must stay alive until create returns (SAI does not retain caller memory).
    std::vector<int32_t> bind = {SAI_ACL_BIND_POINT_TYPE_PORT};
    std::vector<int32_t> action = {SAI_ACL_ACTION_TYPE_PACKET_ACTION};
    if (kind == "acl_table" && input.count("bind_point")) bind = symbollist(bind_points, input.at("bind_point"), "bind point");
    if (kind == "acl_table" && input.count("actions")) action = symbollist(action_types, input.at("actions"), "ACL action type");
    if (kind == "acl_table" || kind == "acl_group") {
        sai_attribute_t a{}; a.id = kind == "acl_table" ? sai_attr_id_t(SAI_ACL_TABLE_ATTR_ACL_BIND_POINT_TYPE_LIST) : sai_attr_id_t(SAI_ACL_TABLE_GROUP_ATTR_ACL_BIND_POINT_TYPE_LIST);
        a.value.s32list.count = bind.size(); a.value.s32list.list = bind.data(); attrs.push_back(a);
    }
    if (kind == "acl_table") {
        sai_attribute_t a{}; a.id = SAI_ACL_TABLE_ATTR_ACL_ACTION_TYPE_LIST; a.value.s32list.count = action.size(); a.value.s32list.list = action.data(); attrs.push_back(a);
    }
    check(rawcreate(sw, kind, k, attrs), "create " + kind + " failed; no implicit retry");
    if (kind != "route" && kind != "neighbor") k.text = hex(k.id);
    managed[sw].insert({kind, k.text});
    out = readback(sw, kind, k, "create", input);
} catch (const interface_address::Error& e) { fail(e.status, e.what()); }
void set(sai_tui::Object& out, uint64_t sw, const std::string& kind, const std::string& text, const Attrs& input) try {
    std::lock_guard<std::mutex> serial(operation);
    if (kind == "interface_address") fail(SAI_STATUS_NOT_SUPPORTED, "interface_address is create-only; remove and create instead");
    mutation_guard();
    std::lock_guard<std::mutex> lock(mutex); kindcheck(kind); auto k = key(sw, kind, text);
    auto attrs = prepare(sw, kind, input, false, k);
    // Own list storage across all writes/readback; never retain caller pointers.
    std::vector<sai_object_id_t> mirrors;
    if (kind == "port" && input.count("egress_mirror_sessions")) {
        mirrors = parse_oidlist(input.at("egress_mirror_sessions"));
        sai_attribute_t a{}; a.id = SAI_PORT_ATTR_EGRESS_MIRROR_SESSION;
        a.value.objlist.count = mirrors.size(); a.value.objlist.list = mirrors.empty() ? nullptr : mirrors.data(); attrs.push_back(a);
    }
    size_t applied = 0;
    for (const auto& a : attrs) {
        try { check(rawset(kind, k, a), "SAI set attr " + std::to_string(a.id)); }
        catch (const sai_tui::RpcError& e) {
            std::string detail;
            if (applied) {
                // Earlier writes succeeded: still attempt actual readback, while
                // preserving the original mutation failure as the RPC status.
                try {
                    auto observed = observe(sw, kind, k, names(input));
                    detail = "; partial readback observed {";
                    bool first = true;
                    for (const auto& value : observed.attributes) {
                        if (!first) detail += ", ";
                        first = false; detail += value.first + "=" + value.second;
                    }
                    detail += "}";
                } catch (const sai_tui::RpcError& r) {
                    detail = "; PARTIAL READBACK FAILED status " + std::to_string(r.status) + ": " + r.message;
                }
            }
            fail(e.status, "set " + kind + " " + k.text + " failed at SAI attr " + std::to_string(a.id) + " after " + std::to_string(applied) + " successful writes; partial effects possible, no rollback/retry; use tui_get: " + e.message + detail);
        }
        ++applied;
    }
    if (kind == "port" && input.count("egress_mirror_sessions")) {
        try { list(kind, k, SAI_PORT_ATTR_EGRESS_MIRROR_SESSION); }
        catch (const sai_tui::RpcError& e) {
            fail(e.status, "set succeeded; READBACK FAILED for egress_mirror_sessions: " + e.message);
        }
    }
    out = readback(sw, kind, k, "set (" + std::to_string(applied) + " attributes)", input);
} catch (const interface_address::Error& e) { fail(e.status, e.what()); }
void remove(uint64_t sw, const std::string& kind, const std::string& text) try {
    std::lock_guard<std::mutex> serial(operation);
    if (kind == "interface_address") { interface_address::remove(sw, text); return; }
    mutation_guard();
    std::lock_guard<std::mutex> lock(mutex); mutablekind(kind, false);
    if (kind == "port") fail(SAI_STATUS_NOT_SUPPORTED, "port removal is outside bounded API");
    auto k = key(sw, kind, text);
    check(rawremove(kind, k), "remove " + kind + " " + k.text + " failed; no retry");
    // Read the full observation, not just the first immutable field. SDKs
    // sometimes decode VLAN/group/member identity fields from stale OID bits.
    try { observe(sw, kind, k); }
    catch (const sai_tui::RpcError& e) {
        const bool standalone_oid = kind != "neighbor" && kind != "route" && kind != "fdb";
        if (e.status == SAI_STATUS_ITEM_NOT_FOUND ||
            (standalone_oid && e.status == SAI_STATUS_INVALID_OBJECT_ID)) {
            managed[sw].erase({kind, k.text}); return;
        }
        fail(e.status, "remove succeeded; absence could not be confirmed for " + kind + " " + k.text + ": " + e.message);
    }
    fail(kind == "acl_group" ? SAI_STATUS_NOT_SUPPORTED : SAI_STATUS_FAILURE,
         "remove returned success but object still readable: " + kind + " " + k.text +
         "; absence unverified (SDK may decode stale identity fields); no retry or fabricated success");
} catch (const interface_address::Error& e) { fail(e.status, e.what()); }
void snapshot(sai_tui::Inventory& out, uint64_t sw) {
    std::lock_guard<std::mutex> serial(operation);
    out.objects.clear(); out.warnings.clear();
    // list takes the shared SAI lock itself; do not move below lock(mutex).
    bool inventory_failed = false;
    try { for (const auto& obs : interface_address::list(sw)) out.objects.push_back(address_object(obs)); }
    catch (const interface_address::Error& e) {
        inventory_failed = true;
        out.warnings.push_back("interface_address inventory failed status " + std::to_string(e.status) + ": " + e.what());
    }
    auto backend = backend_attributes();
    if (inventory_failed) { backend["preset_api"] = "0"; backend["interface_address_backend"] = "failed"; }
    std::lock_guard<std::mutex> lock(mutex);
    out.warnings.push_back("Enumeration is limited to SAI switch ports/default VLAN/default virtual router/default bridge, their members, reachable 1D bridge RIFs, port egress mirror sessions, and objects created through this service in this server process; non-default VLAN/L3/ACL/mirror objects from other clients or previous processes are not exhaustively discoverable. Default 1Q bridge router ports do not expose individual VLAN RIF OIDs. No persistence.");
    out.warnings.push_back("FDB enumeration is unavailable; use tui_get(fdb, known-key). Notification-derived legacy FDB state is not used as ASIC inventory.");
    std::set<std::pair<std::string, std::string>> seen;
    std::function<void(const std::string&, const std::string&)> add;
    add = [&](const std::string& kind, const std::string& text) {
        if (!seen.insert({kind, text}).second) return;
        try {
            auto k = key(sw, kind, text); out.objects.push_back(observe(sw, kind, k));
            auto attrs = out.objects.back().attributes;
            if (kind == "port" && attrs.count("egress_mirror_sessions")) for (auto id : parse_oidlist(attrs.at("egress_mirror_sessions"))) add("mirror_session", hex(id));
            if (kind == "vlan") for (auto id : list(kind, k, SAI_VLAN_ATTR_MEMBER_LIST)) add("vlan_member", hex(id));
            if (kind == "bridge") for (auto id : list(kind, k, SAI_BRIDGE_ATTR_PORT_LIST)) add("bridge_port", hex(id));
            if (kind == "vlan_member") add("bridge_port", attrs.at("bridge_port"));
            if (kind == "bridge_port" && attrs.count("router_interface") && attrs.at("router_interface") != "0x0") add("router_interface", attrs.at("router_interface"));
        } catch (const sai_tui::RpcError& e) { out.warnings.push_back("get " + kind + " " + text + " failed status " + std::to_string(e.status) + ": " + e.message); }
    };
    add("switch", hex(sw));
    for (auto& object : out.objects) if (object.kind == "switch")
        object.attributes.insert(backend.begin(), backend.end());
    // Discovery must not depend on unrelated switch attributes (e.g. src_mac)
    // being readable. Each default and the port list has its own error boundary.
    auto sk = key(sw, "switch", hex(sw));
    const std::pair<const char*, sai_attr_id_t> defaults[] = {
        {"vlan", SAI_SWITCH_ATTR_DEFAULT_VLAN_ID},
        {"virtual_router", SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID},
        {"bridge", SAI_SWITCH_ATTR_DEFAULT_1Q_BRIDGE_ID}};
    for (const auto& d : defaults) {
        try { auto id = read("switch", sk, d.second).value.oid; if (id) add(d.first, hex(id)); }
        catch (const sai_tui::RpcError& e) { out.warnings.push_back("discover default " + std::string(d.first) + " failed status " + std::to_string(e.status) + ": " + e.message); }
    }
    try { for (auto id : list("switch", sk, SAI_SWITCH_ATTR_PORT_LIST)) add("port", hex(id)); }
    catch (const sai_tui::RpcError& e) { out.warnings.push_back("discover ports failed status " + std::to_string(e.status) + ": " + e.message); }
    for (const auto& item : managed[sw]) add(item.first, item.second);
    std::set<std::string> capability_warnings;
    for (const auto& object : out.objects) for (const auto& attr : object.attributes)
        if (attr.first.find("unavailable.") == 0)
            capability_warnings.insert(object.kind + "." + attr.first.substr(12) + ": " + attr.second + "; never cached or treated as verified");
    out.warnings.insert(out.warnings.end(), capability_warnings.begin(), capability_warnings.end());
}
void port_counters(std::map<std::string, int64_t>& out, uint64_t, const std::string& text) {
    std::lock_guard<std::mutex> serial(operation);
    std::lock_guard<std::mutex> lock(mutex); auto id = oid(text); out.clear();
    auto p = api<sai_port_api_t>(SAI_API_PORT);
    if (!p->get_port_stats) fail(SAI_STATUS_NOT_SUPPORTED, "port stats API unavailable");
    const std::pair<const char*, sai_stat_id_t> stats[] = {
        {"in_octets", SAI_PORT_STAT_IF_IN_OCTETS}, {"out_octets", SAI_PORT_STAT_IF_OUT_OCTETS},
        {"in_packets", SAI_PORT_STAT_IF_IN_UCAST_PKTS}, {"out_packets", SAI_PORT_STAT_IF_OUT_UCAST_PKTS},
        {"in_errors", SAI_PORT_STAT_IF_IN_ERRORS}, {"out_errors", SAI_PORT_STAT_IF_OUT_ERRORS},
        {"in_discards", SAI_PORT_STAT_IF_IN_DISCARDS}, {"out_discards", SAI_PORT_STAT_IF_OUT_DISCARDS}};
    // RPC map has no warning field: omitted keys are the explicit availability signal.
    auto unsupported = [](sai_status_t s) {
        return s == SAI_STATUS_NOT_SUPPORTED || s == SAI_STATUS_NOT_IMPLEMENTED ||
               s == SAI_STATUS_ATTR_NOT_SUPPORTED_0 || s == SAI_STATUS_ATTR_NOT_IMPLEMENTED_0 ||
               s == SAI_STATUS_INVALID_ATTRIBUTE_0;
    };
    for (const auto& stat : stats) {
        uint64_t n = 0; auto statid = stat.second; auto s = p->get_port_stats(id, 1, &statid, &n);
        if (unsupported(s)) continue;
        check(s, std::string("get port counter ") + stat.first);
        if (std::string(stat.first) == "in_packets" || std::string(stat.first) == "out_packets") {
            bool in = stat.first[0] == 'i'; uint64_t m = 0, b = 0;
            sai_stat_id_t mid = in ? SAI_PORT_STAT_IF_IN_MULTICAST_PKTS : SAI_PORT_STAT_IF_OUT_MULTICAST_PKTS;
            sai_stat_id_t bid = in ? SAI_PORT_STAT_IF_IN_BROADCAST_PKTS : SAI_PORT_STAT_IF_OUT_BROADCAST_PKTS;
            auto ms = p->get_port_stats(id, 1, &mid, &m); auto bs = p->get_port_stats(id, 1, &bid, &b);
            // A real failure in either component must not be hidden by an
            // unsupported status on the other component.
            if (!unsupported(ms)) check(ms, "get multicast packet counter");
            if (!unsupported(bs)) check(bs, "get broadcast packet counter");
            if (unsupported(ms) || unsupported(bs)) continue;
            n += m + b;
        }
        int64_t bits; static_assert(sizeof(bits) == sizeof(n), "64-bit thrift counters required"); std::memcpy(&bits, &n, sizeof(bits)); out[stat.first] = bits;
    }
    if (out.empty()) fail(SAI_STATUS_NOT_SUPPORTED, "no bounded port counters supported; all eight keys unavailable");
}
} // namespace tui_rpc
