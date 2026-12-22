// rkoplog.cpp —— 从 librknnrt 的 verbose 日志里解析模型内存、算力与逐层算子耗时
//
// 数据源（默认 RKNN_LOG_LEVEL>=3，--op-time 时 >=4，runtime 打到 stdout）：
//
//   1) 初始化阶段的显存/内存日志：
//      D RKNN: [...] allocated memory, name: weight, ... size: ..., aligned size: ..., handle: ...
//      D RKNN: [...] Total Internal Memory Size: 6431.25KB
//      D RKNN: [...] Total Weight Memory Size: 3781.62KB
//      -> 权重/内部/其他/总内存（口径与 rknn.eval_memory 一致）
//
//   2) level>=3 的静态表：
//      Feature Tensor Information Table（特征张量形状）
//      Const Tensor Information Table（权重形状）
//      -> 由卷积权重形状 × 输出特征空间尺寸算 MACs / 2×MAC 算力
//
//   3) level>=4 的每帧层表（--op-time）：
//      Network Layer Information Table
//      -> ops_report.txt 逐层算子耗时 + 火焰图数据，并用层表精确统计算力
//
// 每个 rknn_run 打一张表，所以表的序号就是帧号（多线程时按表到达顺序排）。
//
// 产出：
//   默认模式：解析模型内存/算力，写进 rkperf.log 与 summary/
//   --op-time：额外产出 ops_report.txt（每帧层表+聚合排行）与 ops_report_folded.txt

#include "rkoplog.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include "rklog.h"
#include "rkutil.h"

namespace {

int  g_rfd = -1;                  // 读端
int  g_wfd = -1;                  // 写端（交给子进程）
FILE *g_report = nullptr;         // ops_report.txt
FILE *g_folded = nullptr;         // ops_folded.txt（火焰图 collapsed stacks）
std::string g_report_path;
std::string g_folded_path;
std::thread g_reader;
bool g_configured = false;        // setup() 是否成功接管过日志
bool g_op_time = false;           // 是否 --op-time（需要写逐层报表）
std::atomic<bool> g_stop{false};
std::atomic<bool> g_eof{false};
std::atomic<long> g_frames{0};

rkmodel::info g_model;

struct row {
    int         id = 0;
    std::string op;
    std::string dtype;
    std::string target;
    std::string in_shape;
    std::string out_shape;
    unsigned long long c_ddr = 0, c_npu = 0, c_tot = 0;
    double      time_us = 0;
    bool        has_mac = false;
    double      mac[3] = {0, 0, 0};
    bool        has_wl = false;
    double      wl[3] = {0, 0, 0};
    long        rw_kb = 0;
    std::string name;
};

struct op_agg {
    long   calls = 0;
    double cpu_us = 0, gpu_us = 0, npu_us = 0, total_us = 0;
};

struct frame_agg {
    int    frame = 0;
    int    ops = 0;
    double elapsed_us = 0;
    long   rw_kb = 0;
};

std::map<std::string, op_agg> g_ops;        // 只由读线程写，finish 里 join 之后再读
std::vector<frame_agg>        g_frame_sums;

double mono_ns()
{
    return rkutil::mono_seconds() * 1e9;
}

bool starts_with(const std::string &s, const char *p)
{
    return s.compare(0, strlen(p), p) == 0;
}

bool is_sep_line(const std::string &s)
{
    bool seen = false;
    for (char c : s) {
        if (c == '-') { seen = true; continue; }
        if (c == ' ' || c == '\t' || c == '\r') continue;
        return false;
    }
    return seen;
}

std::string trim(const std::string &s)
{
    size_t b = 0, e = s.size();
    while (b < e && isspace((unsigned char)s[b])) b++;
    while (e > b && isspace((unsigned char)s[e - 1])) e--;
    return s.substr(b, e - b);
}

// runtime 的每一行都带日志前缀：
//   D RKNN: [14:56:20.788] 1    InputOperator  UINT8  CPU  ...
// 解析前把它剥掉，剩下的才是表格内容。
std::string strip_prefix(const std::string &line)
{
    size_t p = line.find("RKNN: [");
    if (p == std::string::npos) return line;
    size_t e = line.find("] ", p);
    if (e == std::string::npos) return line;
    return line.substr(e + 2);
}

bool is_uint(const std::string &s)
{
    if (s.empty()) return false;
    for (char c : s)
        if (!isdigit((unsigned char)c)) return false;
    return true;
}

// 从 "key: value, ..." 中抠出 value（到下一个逗号）
bool field_after(const std::string &s, const char *key, std::string &out)
{
    size_t p = s.find(key);
    if (p == std::string::npos) return false;
    p += strlen(key);
    size_t e = s.find(',', p);
    out = trim(s.substr(p, e == std::string::npos ? std::string::npos : e - p));
    return true;
}

bool field_u64(const std::string &s, const char *key, unsigned long long &out)
{
    std::string v;
    if (!field_after(s, key, v) || v.empty()) return false;
    char *end = nullptr;
    errno = 0;
    unsigned long long x = strtoull(v.c_str(), &end, 0);
    if (end == v.c_str() || errno != 0) return false;
    out = x;
    return true;
}

// ---------------- 模型内存解析 ----------------

struct alloc_blk {
    std::string name;
    unsigned long long size = 0;
};

std::map<std::string, alloc_blk> g_live;
std::map<std::string, uint64_t> g_live_by_name;
std::map<std::string, uint64_t> g_peak_by_name;
uint64_t g_live_bytes = 0;
uint64_t g_peak_bytes = 0;
double g_weight_kb = 0.0;
double g_internal_kb = 0.0;

void note_alloc(bool alloc, const std::string &line)
{
    std::string name;
    if (!field_after(line, "name: ", name) || name.empty()) name = "unknown";
    unsigned long long aligned = 0;
    if (!field_u64(line, ", aligned size: ", aligned)) {
        if (!field_u64(line, ", size: ", aligned)) return;
    }

    std::string key;
    unsigned long long h = 0;
    if (field_u64(line, ", handle: ", h)) {
        key = "h:" + std::to_string(h);
    } else {
        std::string v;
        if (field_after(line, ", virt addr: ", v)) key = "v:" + v;
        else if (field_u64(line, ", fd: ", h)) key = "f:" + std::to_string(h);
        else key = "n:" + name;
    }

    auto it = g_live.find(key);
    if (it != g_live.end()) {
        g_live_bytes -= it->second.size;
        auto nit = g_live_by_name.find(it->second.name);
        if (nit != g_live_by_name.end()) {
            if (nit->second > it->second.size) nit->second -= it->second.size;
            else { g_live_by_name.erase(nit); }
        }
    }
    if (alloc) {
        g_live[key] = alloc_blk{name, aligned};
        g_live_bytes += aligned;
        g_live_by_name[name] += aligned;
        if (g_live_bytes > g_peak_bytes) {
            g_peak_bytes = g_live_bytes;
            g_peak_by_name = g_live_by_name;
        }
    } else {
        if (it != g_live.end()) g_live.erase(it);
    }
}

void note_total_kb(const std::string &line, const char *key, double &acc)
{
    size_t p = line.find(key);
    if (p == std::string::npos) return;
    p += strlen(key);
    while (p < line.size() && isspace((unsigned char)line[p])) p++;
    char *end = nullptr;
    double v = strtod(line.c_str() + p, &end);
    if (end != line.c_str() + p && v > 0)
        acc += v;
}

// ---------------- 静态表（特征张量 / 常量张量） ----------------

struct feat_t {
    int id = 0;
    std::string user;
    std::string tensor;
    std::vector<long long> shape;
};

struct const_t {
    int id = 0;
    std::string user;
    std::string tensor;
    std::string dtype;
    std::vector<long long> shape;
};

std::vector<feat_t> g_feats;
std::vector<const_t> g_consts;

bool parse_shape_token(const std::string &s, std::vector<long long> &out)
{
    size_t l = s.find('(');
    if (l == std::string::npos) return false;
    size_t r = s.find(')', l);
    if (r == std::string::npos) return false;
    std::string inner = trim(s.substr(l + 1, r - l - 1));
    out.clear();
    if (inner.empty()) return false;

    size_t b = 0;
    for (;;) {
        size_t e = inner.find(',', b);
        std::string t = trim(inner.substr(b, e == std::string::npos ? std::string::npos : e - b));
        if (t.empty()) return false;
        char *end = nullptr;
        errno = 0;
        long long v = strtoll(t.c_str(), &end, 10);
        if (end == t.c_str() || errno != 0) return false;
        out.push_back(v);
        if (e == std::string::npos) break;
        b = e + 1;
    }
    return true;
}

bool parse_feat_row(const std::string &line, feat_t &f)
{
    std::vector<std::string> toks;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && isspace((unsigned char)line[i])) i++;
        if (i >= line.size()) break;
        size_t b = i;
        while (i < line.size() && !isspace((unsigned char)line[i])) i++;
        toks.push_back(line.substr(b, i - b));
    }
    if (toks.size() < 7 || !is_uint(toks[0])) return false;

    // ID User Tensor DataType DataFormat OrigShape NativeShape | ...
    size_t shape_idx = 0;
    for (size_t k = 3; k + 1 < toks.size(); ++k) {
        if (!toks[k].empty() && toks[k][0] == '(' &&
            !toks[k + 1].empty() && toks[k + 1][0] == '(') {
            shape_idx = k;
            break;
        }
    }
    if (shape_idx < 5) return false;

    f.id = atoi(toks[0].c_str());
    f.user = toks[1];
    std::string tensor;
    for (size_t k = 2; k + 2 < shape_idx; ++k) {
        if (!tensor.empty()) tensor += ' ';
        tensor += toks[k];
    }
    if (tensor.empty()) tensor = toks[2];
    f.tensor = tensor;
    return parse_shape_token(toks[shape_idx], f.shape);
}

bool parse_const_row(const std::string &line, const_t &c)
{
    std::vector<std::string> toks;
    size_t i = 0;
    while (i < line.size()) {
        while (i < line.size() && isspace((unsigned char)line[i])) i++;
        if (i >= line.size()) break;
        size_t b = i;
        while (i < line.size() && !isspace((unsigned char)line[i])) i++;
        toks.push_back(line.substr(b, i - b));
    }
    if (toks.size() < 5 || !is_uint(toks[0])) return false;

    // ID User Tensor DataType OrigShape | ...
    size_t shape_idx = 0;
    for (size_t k = 3; k < toks.size(); ++k) {
        if (!toks[k].empty() && toks[k][0] == '(') {
            shape_idx = k;
            break;
        }
    }
    if (shape_idx < 4) return false;

    c.id = atoi(toks[0].c_str());
    c.user = toks[1];
    c.dtype = toks[shape_idx - 1];
    std::string tensor;
    for (size_t k = 2; k + 1 < shape_idx; ++k) {
        if (!tensor.empty()) tensor += ' ';
        tensor += toks[k];
    }
    if (tensor.empty()) tensor = toks[2];
    c.tensor = tensor;
    return parse_shape_token(toks[shape_idx], c.shape);
}

std::string lower_ascii(std::string s)
{
    for (char &ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}

// 统一分隔符为 '/' 并转小写："/model.22/cv3.0" -> "/model/22/cv3/0"
std::string norm_path(const std::string &s)
{
    std::string out;
    out.reserve(s.size() + 2);
    out.push_back('/');
    bool prev_slash = true;
    for (char ch : s) {
        ch = (char)tolower((unsigned char)ch);
        if (ch == '.' || ch == '/') {
            if (!prev_slash) { out.push_back('/'); prev_slash = true; }
        } else {
            out.push_back(ch);
            prev_slash = false;
        }
    }
    if (out.size() > 1 && out.back() == '/') out.pop_back();
    return out;
}

// 去掉末尾的 (_tileN)?(_iN)?（模拟一个正则替换周期）
std::string strip_one_codegen_suffix(const std::string &in)
{
    std::string s = in;
    // 末尾 _i<digits>
    size_t p_i = std::string::npos;
    {
        size_t p = s.rfind("_i");
        if (p != std::string::npos && p + 2 < s.size()) {
            bool digits = true;
            for (size_t k = p + 2; k < s.size(); ++k)
                if (!isdigit((unsigned char)s[k])) { digits = false; break; }
            if (digits) p_i = p;
        }
    }
    if (p_i != std::string::npos) {
        // 看 _i 前面是不是 _tile<digits>
        std::string prefix = s.substr(0, p_i);
        size_t p_t = prefix.rfind("_tile");
        if (p_t != std::string::npos && p_t + 5 < prefix.size()) {
            bool digits = true;
            for (size_t k = p_t + 5; k < prefix.size(); ++k)
                if (!isdigit((unsigned char)prefix[k])) { digits = false; break; }
            if (digits) return prefix.substr(0, p_t);
        }
        return prefix;
    }
    // 末尾 _tile<digits>
    {
        size_t p = s.rfind("_tile");
        if (p != std::string::npos && p + 5 < s.size()) {
            bool digits = true;
            for (size_t k = p + 5; k < s.size(); ++k)
                if (!isdigit((unsigned char)s[k])) { digits = false; break; }
            if (digits) return s.substr(0, p);
        }
    }
    return s;
}

std::vector<std::string> weight_merge_variants(const std::string &tensor)
{
    std::string base = tensor;
    for (const char *suf : {".weight", ".bias"}) {
        size_t n = strlen(suf);
        if (base.size() > n && base.compare(base.size() - n, n, suf) == 0) {
            base.resize(base.size() - n);
            break;
        }
    }

    std::vector<std::string> out;
    auto add = [&](const std::string &x) {
        if (x.empty()) return;
        if (std::find(out.begin(), out.end(), x) == out.end()) out.push_back(x);
    };

    add(base);
    std::string cur = base;
    for (int it = 0; it < 4; ++it) {
        std::string nxt = strip_one_codegen_suffix(cur);
        if (nxt == cur) break;
        cur = nxt;
        add(cur);
    }

    // 对每个变体再尝试去掉末尾的 [_./]conv（小写，和 codegen 的 "_conv_i1" 对齐）
    size_t n = out.size();
    for (size_t i = 0; i < n; ++i) {
        const std::string &x = out[i];
        if (x.size() > 5) {
            std::string tail = x.substr(x.size() - 5);
            if (tail == "_conv" || tail == ".conv" || tail == "/conv")
                add(x.substr(0, x.size() - 5));
        }
    }
    return out;
}

bool boundary_contains(const std::string &hay, const std::string &needle)
{
    size_t pos = 0;
    while ((pos = hay.find(needle, pos)) != std::string::npos) {
        bool left_ok = (pos == 0 || hay[pos - 1] == '/');
        size_t end = pos + needle.size();
        bool right_ok = (end >= hay.size() || hay[end] == '/' || hay[end] == '_');
        if (left_ok && right_ok) return true;
        ++pos;
    }
    return false;
}

const feat_t *infer_output_shape(const const_t &c, long long out_c,
                                 const std::vector<feat_t> &feats,
                                 const std::vector<std::string> &norm_feats,
                                 std::string *how = nullptr)
{
    if (how) *how = "none";

    // 权重的各种名字变体 -> 路径后缀（只接受 >=2 段，避免把 "conv" 这种通用词乱匹配）
    std::map<std::string, int> suffix_score;
    for (const std::string &base : weight_merge_variants(c.tensor)) {
        std::string nb = norm_path(base);
        std::vector<std::string> toks;
        size_t b = 0;
        while (b < nb.size()) {
            while (b < nb.size() && nb[b] == '/') b++;
            if (b >= nb.size()) break;
            size_t e = nb.find('/', b);
            toks.push_back(nb.substr(b, e == std::string::npos ? std::string::npos : e - b));
            if (e == std::string::npos) break;
            b = e + 1;
        }
        for (size_t L = toks.size(); L >= 2; --L) {
            std::string suf;
            for (size_t k = toks.size() - L; k < toks.size(); ++k) {
                if (!suf.empty()) suf += '/';
                suf += toks[k];
            }
            auto it = suffix_score.find(suf);
            if (it == suffix_score.end() || it->second < (int)L)
                suffix_score[suf] = (int)L;
        }
    }

    const feat_t *best_f = nullptr;
    int best_score = 0;
    int best_id = 0;
    bool best_after = false;
    if (!suffix_score.empty()) {
        for (size_t fi = 0; fi < feats.size(); ++fi) {
            const feat_t &f = feats[fi];
            if (f.shape.size() != 4 || f.shape[1] != out_c) continue;
            int sc = 0;
            for (const auto &kv : suffix_score) {
                if (kv.second > sc && boundary_contains(norm_feats[fi], kv.first))
                    sc = kv.second;
            }
            if (sc < 2) continue;
            const int dist = std::abs(f.id - (c.id + 1));
            const bool after = (f.id >= c.id);
            bool better = false;
            if (sc > best_score) better = true;
            else if (sc == best_score) {
                if (!best_f) better = true;
                else if ((after && !best_after) ||
                         (after == best_after && dist < std::abs(best_id - (c.id + 1))))
                    better = true;
            }
            if (better) {
                best_score = sc;
                best_f = &f;
                best_id = f.id;
                best_after = after;
            }
        }
    }
    if (best_f) {
        if (how) *how = "name";
        return best_f;
    }

    // 回退 1：下一层的输入张量（顺序融合层常见，如 ConvAdd 的输出名不带模块路径）
    for (const feat_t &f : feats) {
        if (f.shape.size() == 4 && f.shape[1] == out_c && f.id == c.id + 1) {
            if (how) *how = "next";
            return &f;
        }
    }

    // 回退 2：向后找通道一致、空间尺寸可整除输入尺寸的最近特征
    const std::vector<long long> *inp = nullptr;
    for (const feat_t &f : feats) {
        if (f.id == c.id && f.shape.size() == 4) { inp = &f.shape; break; }
    }
    for (const feat_t &f : feats) {
        if (f.id <= c.id || f.shape.size() != 4 || f.shape[1] != out_c) continue;
        if (inp && inp->at(2) > 0 && inp->at(3) > 0 && f.shape[2] > 0 && f.shape[3] > 0) {
            if (f.shape[2] > inp->at(2) || f.shape[3] > inp->at(3)) continue;
            if (inp->at(2) % f.shape[2] != 0 || inp->at(3) % f.shape[3] != 0) continue;
        } else if (inp) {
            continue;
        }
        if (how) *how = "near";
        return &f;
    }
    return nullptr;
}

void finalize_static_compute()
{
    if (g_consts.empty() || g_feats.empty()) return;

    std::map<std::string, std::vector<long long>> bias_shapes;
    for (const const_t &c : g_consts) {
        if (c.shape.size() == 1 && c.tensor.find("bias") != std::string::npos) {
            bias_shapes[std::to_string(c.id) + "|" + c.user].push_back(c.shape[0]);
        }
    }

    std::vector<std::string> norm_feats;
    norm_feats.reserve(g_feats.size());
    for (const feat_t &f : g_feats) norm_feats.push_back(norm_path(f.tensor));

    rkmodel::compute_info ci;
    for (const const_t &c : g_consts) {
        if (c.user.compare(0, 4, "Conv") != 0) continue;
        if (c.shape.size() != 4) continue;
        if (c.tensor.find("bias") != std::string::npos) continue;

        long long out_c = 0;
        auto bit = bias_shapes.find(std::to_string(c.id) + "|" + c.user);
        if (bit != bias_shapes.end() && !bit->second.empty()) {
            out_c = bit->second[0];
        } else if (c.user.compare(0, 13, "ConvTranspose") == 0 && c.shape.size() > 1) {
            out_c = c.shape[1];
        } else {
            out_c = c.shape[0];
        }
        if (out_c <= 0) continue;

        const feat_t *of = infer_output_shape(c, out_c, g_feats, norm_feats);
        if (!of) continue;

        unsigned long long prod = 1;
        bool ok = true;
        for (long long d : c.shape) {
            if (d <= 0) { ok = false; break; }
            prod *= (unsigned long long)d;
        }
        if (!ok || of->shape.size() != 4) continue;

        unsigned long long N = 0, H = 0, W = 0;
        if (c.user.compare(0, 13, "ConvTranspose") == 0) {
            const std::vector<long long> *inp = nullptr;
            for (const feat_t &f : g_feats) {
                if (f.id == c.id && f.shape.size() == 4) { inp = &f.shape; break; }
            }
            if (!inp) continue;
            N = (unsigned long long)(*inp)[0];
            H = (unsigned long long)(*inp)[2];
            W = (unsigned long long)(*inp)[3];
        } else {
            N = (unsigned long long)of->shape[0];
            H = (unsigned long long)of->shape[2];
            W = (unsigned long long)of->shape[3];
        }
        if (!N || !H || !W) continue;

        unsigned long long macs = prod * N * H * W;
        ci.macs += macs;
        ci.conv_layers++;
        ci.macs_by_dtype[rkmodel::dtype_category(c.dtype)] += macs;
    }

    if (ci.conv_layers > 0) {
        ci.ops = ci.macs * 2;
        ci.valid = true;
        ci.source = "runtime-static-tables";
        g_model.compute = ci;
    }
}

// ---------------- 逐层层表解析（--op-time，level 4） ----------------

// "762676/921600/921600"
bool parse_triple_u64(const std::string &s, unsigned long long &a,
                      unsigned long long &b, unsigned long long &c)
{
    size_t p1 = s.find('/');
    if (p1 == std::string::npos) return false;
    size_t p2 = s.find('/', p1 + 1);
    if (p2 == std::string::npos) return false;

    std::string x = s.substr(0, p1), y = s.substr(p1 + 1, p2 - p1 - 1), z = s.substr(p2 + 1);
    if (!is_uint(x) || !is_uint(y) || !is_uint(z)) return false;
    a = strtoull(x.c_str(), nullptr, 10);
    b = strtoull(y.c_str(), nullptr, 10);
    c = strtoull(z.c_str(), nullptr, 10);
    return true;
}

// "4.48/0.00/0.00"
bool parse_triple_double(const std::string &s, double v[3])
{
    size_t p1 = s.find('/');
    if (p1 == std::string::npos) return false;
    size_t p2 = s.find('/', p1 + 1);
    if (p2 == std::string::npos) return false;

    std::string x = s.substr(0, p1), y = s.substr(p1 + 1, p2 - p1 - 1), z = s.substr(p2 + 1);
    char *end = nullptr;
    v[0] = strtod(x.c_str(), &end);
    if (end == x.c_str()) return false;
    v[1] = strtod(y.c_str(), nullptr);
    v[2] = strtod(z.c_str(), nullptr);
    return true;
}

// 一行层数据。CPU 行会少 MacUsage 列，所以不能按固定列号取，
// 而是先找 "a/b/c" 那个 Cycles token，再按它往后取。
bool parse_row(const std::string &line, row &r)
{
    if (line.empty() || !isdigit((unsigned char)line[0])) return false;

    std::vector<std::pair<size_t, size_t>> tok;   // [begin, end)
    for (size_t i = 0; i < line.size();) {
        while (i < line.size() && isspace((unsigned char)line[i])) i++;
        if (i >= line.size()) break;
        size_t b = i;
        while (i < line.size() && !isspace((unsigned char)line[i])) i++;
        tok.emplace_back(b, i);
    }
    if (tok.size() < 9) return false;

    auto text = [&](size_t k) { return line.substr(tok[k].first, tok[k].second - tok[k].first); };

    r.id     = atoi(text(0).c_str());
    r.op     = text(1);
    r.dtype  = text(2);
    r.target = text(3);

    size_t cyc = 0;
    bool   got = false;
    for (size_t k = 4; k + 1 < tok.size(); ++k) {
        if (parse_triple_u64(text(k), r.c_ddr, r.c_npu, r.c_tot)) { cyc = k; got = true; break; }
    }
    if (!got) return false;

    // Cycles 前面是两个形状列（InputShape / OutputShape）
    if (cyc >= 6) {
        r.in_shape  = text(cyc - 2);
        r.out_shape = text(cyc - 1);
    }

    r.time_us = strtod(text(cyc + 1).c_str(), nullptr);

    size_t k = cyc + 2;
    if (k < tok.size()) {
        std::string t = text(k);
        if (t.find('%') == std::string::npos && t.find('/') != std::string::npos &&
            t.find('.') != std::string::npos) {
            r.has_mac = parse_triple_double(t, r.mac);
            k++;
        }
    }
    if (k < tok.size()) {
        std::string t = text(k);
        if (t.find('%') != std::string::npos) {
            r.has_wl = parse_triple_double(t, r.wl);
            k++;
        }
    }
    if (k < tok.size() && is_uint(text(k))) {
        r.rw_kb = atol(text(k).c_str());
        k++;
    }

    // FullName 是最后一列，形如 "Conv:/model.0/conv/Conv"。
    // 取行内第一个 ':'，再往前吃掉算子名前缀；这样名字里带空格也不会截断。
    size_t colon = line.find(':');
    if (colon != std::string::npos) {
        size_t b = colon;
        while (b > 0 && (isalnum((unsigned char)line[b - 1]) || line[b - 1] == '_')) b--;
        r.name = trim(line.substr(b));
    } else if (k < tok.size()) {
        r.name = trim(line.substr(tok[k].first));
    }
    return true;
}

void parse_tuples(const std::string &s, std::vector<std::vector<long long>> &out)
{
    size_t p = 0;
    while ((p = s.find('(', p)) != std::string::npos) {
        size_t e = s.find(')', p);
        if (e == std::string::npos) break;
        std::vector<long long> sh;
        if (parse_shape_token(s.substr(p, e - p + 1), sh)) out.push_back(sh);
        p = e + 1;
    }
}

// 从层表一行算卷积 MACs：权重形状乘积 × 输出空间点数；ConvTranspose 用输入空间点数
bool row_macs(const row &r, uint64_t &macs)
{
    if (r.op.compare(0, 4, "Conv") != 0) return false;
    std::vector<std::vector<long long>> ins, outs;
    parse_tuples(r.in_shape, ins);
    parse_tuples(r.out_shape, outs);
    if (ins.size() < 2 || ins[1].size() != 4) return false;
    if (outs.empty() || outs[0].size() != 4) return false;

    uint64_t prod = 1;
    for (long long d : ins[1]) {
        if (d <= 0) return false;
        prod *= (uint64_t)d;
    }
    uint64_t N = 0, H = 0, W = 0;
    if (r.op == "ConvTranspose") {
        if (ins[0].size() != 4) return false;
        N = (uint64_t)ins[0][0];
        H = (uint64_t)ins[0][2];
        W = (uint64_t)ins[0][3];
    } else {
        N = (uint64_t)outs[0][0];
        H = (uint64_t)outs[0][2];
        W = (uint64_t)outs[0][3];
    }
    if (!N || !H || !W) return false;
    macs = prod * N * H * W;
    return true;
}

enum {
    ST_IDLE,
    ST_LAYER_HEADER,
    ST_LAYER_ROWS,
    ST_FEAT_HEADER,
    ST_FEAT_ROWS,
    ST_CONST_HEADER,
    ST_CONST_ROWS,
};

struct frame_state {
    int    frame = 0;
    double ts_ns = 0;
    double sum_us = 0;
    long   sum_rw = 0;
    uint64_t macs = 0;
    std::map<std::string, uint64_t> macs_by_dtype;
    long   conv_layers = 0;
    std::vector<row> rows;
};

bool g_layer_compute_set = false;

// 把一条层数据排成官方那种定宽行
void format_layer_row(char *out, size_t n, const row &r)
{
    char mac[48] = "", wl[48] = "", cyc[64];
    if (r.has_mac) snprintf(mac, sizeof(mac), "%.2f/%.2f/%.2f", r.mac[0], r.mac[1], r.mac[2]);
    if (r.has_wl)  snprintf(wl, sizeof(wl), "%.1f%%/%.1f%%/%.1f%%", r.wl[0], r.wl[1], r.wl[2]);
    snprintf(cyc, sizeof(cyc), "%llu/%llu/%llu",
             (unsigned long long)r.c_ddr, (unsigned long long)r.c_npu,
             (unsigned long long)r.c_tot);
    snprintf(out, n, "%-4d %-16s %-8s %-6s %-40s %-22s %-22s %-8.0f %-16s %-18s %-8ld %s",
             r.id, r.op.c_str(), r.dtype.c_str(), r.target.c_str(),
             r.in_shape.c_str(), r.out_shape.c_str(), cyc, r.time_us,
             mac, wl, r.rw_kb, r.name.c_str());
}

const char *kRule =
    "----------------------------------------------------------------------------"
    "------------------------------------------------------------\n";

// "Conv:/model.22/cv3.0/cv3.0.0/conv/Conv" -> "全部;model.22;cv3.0;cv3.0.0;conv;Conv"
// 这就是火焰图的 collapsed stack 格式，层级来自层名里的模块路径。
std::string folded_stack(const std::string &full)
{
    size_t i = full.find(':');
    const std::string p = (i == std::string::npos) ? full : full.substr(i + 1);

    std::string out = "全部";
    size_t b = 0;
    for (;;) {
        size_t e = p.find('/', b);
        std::string seg = p.substr(b, (e == std::string::npos ? p.size() : e) - b);
        if (!seg.empty()) {
            out += ';';
            out += seg;
        }
        if (e == std::string::npos) break;
        b = e + 1;
    }
    return out;
}

// 一帧结束：把这一帧的表写进报表，并累计统计
void end_frame(frame_state &fs)
{
    if (fs.rows.empty()) return;

    if (fs.macs > 0 && !g_layer_compute_set) {
        rkmodel::compute_info ci;
        ci.macs = fs.macs;
        ci.ops = ci.macs * 2;
        ci.conv_layers = fs.conv_layers;
        ci.macs_by_dtype = fs.macs_by_dtype;
        ci.valid = (ci.conv_layers > 0);
        ci.source = "runtime-layer-table";
        if (ci.valid) {
            g_model.compute = ci;
            g_layer_compute_set = true;
        }
    }

    frame_agg fa;
    fa.frame      = fs.frame;
    fa.ops        = (int)fs.rows.size();
    fa.elapsed_us = fs.sum_us;
    fa.rw_kb      = fs.sum_rw;
    g_frame_sums.push_back(fa);

    if (g_report) {
        fprintf(g_report, "%s", kRule);
        fprintf(g_report, " frame %d    %d ops    elapsed %.0f us    rw %ld KB\n",
                fs.frame, fa.ops, fa.elapsed_us, fa.rw_kb);
        fprintf(g_report, "%s", kRule);
        fprintf(g_report, "%-4s %-16s %-8s %-6s %-40s %-22s %-22s %-8s %-16s %-18s %-8s %s\n",
                "ID", "OpType", "DataType", "Target", "InputShape", "OutputShape",
                "Cycles(DDR/NPU/Total)", "Time(us)", "MacUsage(%)",
                "WorkLoad(0/1/2)", "RW(KB)", "FullName");
        fprintf(g_report, "%s", kRule);
        for (const auto &r : fs.rows) {
            char buf[1024];
            format_layer_row(buf, sizeof(buf), r);
            fprintf(g_report, "%s\n", buf);
        }
        fprintf(g_report, "%s", kRule);
        fprintf(g_report, "Total Operator Elapsed Per Frame Time(us): %.0f\n", fa.elapsed_us);
        fprintf(g_report, "Total Memory Read/Write Per Frame Size(KB): %.2f\n\n", (double)fa.rw_kb);
        fflush(g_report);
    }
    if (g_folded) fflush(g_folded);
}

void on_row(const std::string &line, frame_state &fs)
{
    row r;
    if (!parse_row(line, r)) return;

    if (fs.rows.empty()) {
        fs.frame = (int)++g_frames;
        fs.ts_ns = mono_ns();
        fs.sum_us = 0;
        fs.sum_rw = 0;
        fs.macs = 0;
        fs.macs_by_dtype.clear();
        fs.conv_layers = 0;
    }
    fs.rows.push_back(r);
    fs.sum_us += r.time_us;
    fs.sum_rw += r.rw_kb;

    uint64_t rm = 0;
    if (row_macs(r, rm)) {
        fs.macs += rm;
        fs.macs_by_dtype[rkmodel::dtype_category(r.dtype)] += rm;
        fs.conv_layers++;
    }

    if (g_folded) {
        char val[32];
        snprintf(val, sizeof(val), " %ld", (long)llround(r.time_us));
        fputs(folded_stack(r.name).c_str(), g_folded);
        fputs(val, g_folded);
        fputc('\n', g_folded);
    }

    op_agg &a = g_ops[r.op];
    a.calls++;
    a.total_us += r.time_us;
    if (r.target == "CPU")      a.cpu_us += r.time_us;
    else if (r.target == "GPU") a.gpu_us += r.time_us;
    else                        a.npu_us += r.time_us;
}

void feed(const std::string &raw, int &st, frame_state &fs)
{
    const std::string line = strip_prefix(raw);

    // 内存分配 / 释放日志（任意状态下都可能出现）
    if (starts_with(line, "allocated memory, name: ")) {
        note_alloc(true, line);
    } else if (starts_with(line, "free memory, name: ")) {
        note_alloc(false, line);
    } else if (line.find("Total Internal Memory Size:") != std::string::npos) {
        note_total_kb(line, "Total Internal Memory Size:", g_internal_kb);
    } else if (line.find("Total Weight Memory Size:") != std::string::npos) {
        note_total_kb(line, "Total Weight Memory Size:", g_weight_kb);
    }

    if (line.find("Network Layer Information Table") != std::string::npos) {
        fs = frame_state{};
        st = ST_LAYER_HEADER;
        return;
    }
    if (line.find("Feature Tensor Information Table") != std::string::npos) {
        g_feats.clear();
        st = ST_FEAT_HEADER;
        return;
    }
    if (line.find("Const Tensor Information Table") != std::string::npos) {
        g_consts.clear();
        st = ST_CONST_HEADER;
        return;
    }

    switch (st) {
    case ST_IDLE:
        return;
    case ST_LAYER_HEADER:
        if (!line.empty() && isdigit((unsigned char)line[0])) {
            st = ST_LAYER_ROWS;
            on_row(line, fs);
        }
        return;
    case ST_LAYER_ROWS:
        if (!line.empty() && isdigit((unsigned char)line[0])) {
            on_row(line, fs);
            return;
        }
        if (is_sep_line(line)) {          // 表尾的分隔线
            end_frame(fs);
            fs = frame_state{};
            st = ST_IDLE;
        }
        return;
    case ST_FEAT_HEADER:
        if (!line.empty() && isdigit((unsigned char)line[0])) {
            feat_t f;
            if (parse_feat_row(line, f)) g_feats.push_back(f);
            st = ST_FEAT_ROWS;
        }
        return;
    case ST_FEAT_ROWS:
        if (!line.empty() && isdigit((unsigned char)line[0])) {
            feat_t f;
            if (parse_feat_row(line, f)) g_feats.push_back(f);
            return;
        }
        if (is_sep_line(line)) st = ST_IDLE;
        return;
    case ST_CONST_HEADER:
        if (!line.empty() && isdigit((unsigned char)line[0])) {
            const_t c;
            if (parse_const_row(line, c)) g_consts.push_back(c);
            st = ST_CONST_ROWS;
        }
        return;
    case ST_CONST_ROWS:
        if (!line.empty() && isdigit((unsigned char)line[0])) {
            const_t c;
            if (parse_const_row(line, c)) g_consts.push_back(c);
            return;
        }
        if (is_sep_line(line)) {
            finalize_static_compute();
            st = ST_IDLE;
        }
        return;
    }
}

void reader_main()
{
    int st = ST_IDLE;
    frame_state fs;
    std::string pending;
    std::vector<char> buf(64 * 1024);

    while (!g_stop.load()) {
        struct pollfd p = {g_rfd, POLLIN, 0};
        int n = poll(&p, 1, 100);
        if (n <= 0) continue;

        ssize_t r = read(g_rfd, buf.data(), buf.size());
        if (r > 0) {
            // 原样转发，别把被测程序自己的输出吞了
            ssize_t off = 0;
            while (off < r) {
                ssize_t w = write(STDOUT_FILENO, buf.data() + off, (size_t)(r - off));
                if (w <= 0) break;
                off += w;
            }

            pending.append(buf.data(), (size_t)r);
            size_t pos;
            while ((pos = pending.find('\n')) != std::string::npos) {
                std::string line = pending.substr(0, pos);
                pending.erase(0, pos + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                feed(line, st, fs);
            }
        } else if (r == 0) {
            g_eof.store(true);
            break;                     // EOF：子进程（及其子进程）都关了 stdout
        } else if (errno != EINTR) {
            break;
        }
    }

    if (!pending.empty()) feed(pending, st, fs);
    end_frame(fs);                     // 最后一帧可能没有表尾分隔线
}

std::string fmt_bytes(uint64_t b)
{
    char buf[64];
    if (b >= 1024ULL * 1024ULL * 1024ULL)
        snprintf(buf, sizeof(buf), "%.2f GiB", (double)b / 1073741824.0);
    else if (b >= 1024ULL * 1024ULL)
        snprintf(buf, sizeof(buf), "%.2f MiB", (double)b / 1048576.0);
    else if (b >= 1024ULL)
        snprintf(buf, sizeof(buf), "%.1f KiB", (double)b / 1024.0);
    else
        snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)b);
    return buf;
}

std::string compute_summary_text(const rkmodel::compute_info &c)
{
    char buf[512];
    const std::string keys = rkmodel::join_dtype_keys(c.macs_by_dtype);
    bool any_float = false, any_int = false;
    for (const auto &kv : c.macs_by_dtype) {
        if (kv.second == 0) continue;
        if (rkmodel::is_float_dtype(kv.first)) any_float = true;
        else any_int = true;
    }
    const double gmacs = (double)c.macs / 1e9;
    const double gops = (double)c.ops / 1e9;
    if (any_float && !any_int)
        snprintf(buf, sizeof(buf), "%.3f GFLOPs (%s, %.3f GMACs, %ld conv layers)",
                 gops, keys.c_str(), gmacs, c.conv_layers);
    else if (any_int && !any_float)
        snprintf(buf, sizeof(buf), "%.3f GOPS (%s, %.3f GMACs, %ld conv layers)",
                 gops, keys.c_str(), gmacs, c.conv_layers);
    else
        snprintf(buf, sizeof(buf), "%.3f GOPS/FLOPs (%s, %.3f GMACs, %ld conv layers)",
                 gops, keys.c_str(), gmacs, c.conv_layers);
    return buf;
}

std::string compute_breakdown_text(const rkmodel::compute_info &c)
{
    std::string out;
    for (const auto &kv : c.macs_by_dtype) {
        if (kv.second == 0) continue;
        if (!out.empty()) out += ", ";
        char buf[128];
        const bool flt = rkmodel::is_float_dtype(kv.first);
        snprintf(buf, sizeof(buf), "%s %.3f %s", kv.first.c_str(),
                 (double)kv.second * 2.0 / 1e9, flt ? "GFLOPs" : "GOPS");
        out += buf;
    }
    return out;
}

void write_report_model_section(FILE *f)
{
    const auto &m = g_model.memory;
    const auto &c = g_model.compute;
    if (!m.valid && !c.valid) return;

    fprintf(f, "%s", kRule);
    fprintf(f, "      Model Memory & Compute\n");
    fprintf(f, "%s", kRule);
    if (m.valid) {
        fprintf(f, "Model Weight Memory:   %s (%llu B)\n",
                fmt_bytes(m.weight_bytes).c_str(), (unsigned long long)m.weight_bytes);
        fprintf(f, "Model Internal Memory: %s (%llu B)\n",
                fmt_bytes(m.internal_bytes).c_str(), (unsigned long long)m.internal_bytes);
        fprintf(f, "Model Other Memory:    %s (%llu B)\n",
                fmt_bytes(m.other_bytes).c_str(), (unsigned long long)m.other_bytes);
        fprintf(f, "Model Total Memory:    %s (%llu B)\n",
                fmt_bytes(m.total_bytes).c_str(), (unsigned long long)m.total_bytes);
    }
    if (c.valid) {
        fprintf(f, "Model Compute:         %s\n", compute_summary_text(c).c_str());
        std::string br = compute_breakdown_text(c);
        if (!br.empty()) fprintf(f, "Model Compute Detail:  %s (2 ops/MAC, source=%s)\n",
                                 br.c_str(), c.source.c_str());
    }
    fprintf(f, "%s", kRule);
}

void finalize_memory()
{
    auto &m = g_model.memory;
    m.weight_bytes = (uint64_t)llround(g_weight_kb * 1024.0);
    m.internal_bytes = (uint64_t)llround(g_internal_kb * 1024.0);
    m.total_bytes = g_peak_bytes;
    if (m.total_bytes == 0 && (m.weight_bytes || m.internal_bytes))
        m.total_bytes = m.weight_bytes + m.internal_bytes;
    if (m.total_bytes > m.weight_bytes + m.internal_bytes)
        m.other_bytes = m.total_bytes - m.weight_bytes - m.internal_bytes;
    else
        m.other_bytes = 0;
    m.buffers = g_peak_by_name;
    m.valid = (m.weight_bytes > 0 || m.internal_bytes > 0 || m.total_bytes > 0);
}

}  // namespace

namespace rkoplog {

bool setup(const std::string &report_path, bool op_time)
{
    if (g_wfd >= 0) return true;
    g_op_time = op_time;

    int fds[2];
    if (pipe(fds) != 0) {
        rklog::warn(std::string("runtime-log: pipe() failed: ") + strerror(errno));
        return false;
    }
    // 读端 close-on-exec；写端要跟着 exec 走（清掉 CLOEXEC）
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, 0);
    g_rfd = fds[0];
    g_wfd = fds[1];

    if (op_time) {
        g_report = fopen(report_path.c_str(), "w");
        if (!g_report) {
            rklog::warn("op-time: open " + report_path + " failed: " + strerror(errno));
            // 逐层报表打不开是致命降级；默认模式没报表文件，共用同一套管道。
            close(g_rfd);
            close(g_wfd);
            g_rfd = g_wfd = -1;
            return false;
        }
        g_report_path = report_path;
        {
            // ops_report.txt -> ops_report_folded.txt
            size_t dot = report_path.rfind('.');
            g_folded_path = (dot == std::string::npos)
                                ? report_path + "_folded.txt"
                                : report_path.substr(0, dot) + "_folded.txt";
        }

        g_folded = fopen(g_folded_path.c_str(), "w");
        if (!g_folded)
            rklog::warn("op-time: open " + g_folded_path + " failed: " + strerror(errno));

        fprintf(g_report,
                "# rkperf --op-time 逐层算子耗时\n"
                "# 数据来源：librknnrt 在 RKNN_LOG_LEVEL=4 时打印的 "
                "Network Layer Information Table（每个 rknn_run 一张）\n\n");
        fflush(g_report);
    }
    g_configured = true;
    return true;
}

int child_fd() { return g_wfd; }

bool enabled() { return g_wfd >= 0; }

void start()
{
    if (g_wfd < 0) return;
    close(g_wfd);                 // 父进程不再持有写端，否则永远等不到 EOF
    g_wfd = -1;
    g_reader = std::thread(reader_main);
}

void finish()
{
    if (!g_configured)
        return;
    if (g_rfd < 0 && !g_report && !g_folded) {
        finalize_memory();
        return;
    }

    if (g_reader.joinable()) {
        // 先等读线程把管道里剩下的数据读完（子进程退出后写端就关了，EOF 很快到）。
        // 万一有孙进程攥着 stdout 不放，最多等 2 秒就强制收工。
        for (int i = 0; i < 200 && !g_eof.load(); ++i) {
            struct timespec ts = {0, 10L * 1000 * 1000};
            nanosleep(&ts, nullptr);
        }
        g_stop.store(true);
        g_reader.join();
    } else {
        // 读线程还没起来（比如 attach 失败/子进程没放行）：直接关掉两端
        if (g_wfd >= 0) {
            close(g_wfd);
            g_wfd = -1;
        }
    }

    if (g_rfd >= 0) {
        close(g_rfd);
        g_rfd = -1;
    }

    finalize_memory();
    if (g_model.compute.valid && g_model.compute.ops == 0)
        g_model.compute.ops = g_model.compute.macs * 2;

    // ---- 模型内存 / 算力写进主日志 ----
    const auto &m = g_model.memory;
    if (m.valid) {
        char line[512];
        snprintf(line, sizeof(line),
                 "model memory: total %s (%llu B) = weight %s + internal %s + other %s",
                 fmt_bytes(m.total_bytes).c_str(), (unsigned long long)m.total_bytes,
                 fmt_bytes(m.weight_bytes).c_str(), fmt_bytes(m.internal_bytes).c_str(),
                 fmt_bytes(m.other_bytes).c_str());
        rklog::info(line);
        if (!m.buffers.empty()) {
            std::vector<std::pair<std::string, uint64_t>> bs(m.buffers.begin(), m.buffers.end());
            std::sort(bs.begin(), bs.end(), [](const auto &a, const auto &b) {
                return a.second > b.second;
            });
            std::string detail = "model memory buffers:";
            for (const auto &kv : bs) {
                detail += " " + kv.first + "=" + fmt_bytes(kv.second);
            }
            rklog::info(detail);
        }
    } else {
        rklog::warn("model memory: 未在 runtime 日志中捕获到模型内存信息"
                    "（目标未加载 RKNN 模型、RKNN_LOG_LEVEL 被覆盖，或关闭了采集）");
    }
    const auto &c = g_model.compute;
    if (c.valid) {
        rklog::info("model compute: " + compute_summary_text(c) +
                    " [source=" + c.source + ", 2 ops/MAC]");
        std::string br = compute_breakdown_text(c);
        if (!br.empty()) rklog::info("model compute detail: " + br);
    } else {
        rklog::warn("model compute: 未解析到卷积层权重/形状（模型可能不含 Conv 层）");
    }

    // ---- --op-time 的逐层报表与摘要 ----
    if (g_op_time) {
        const long frames = g_frames.load();
        if (frames == 0) {
            if (g_report) {
                write_report_model_section(g_report);
                fprintf(g_report, "没有捕获到层表（RKNN_LOG_LEVEL 未生效？模型没跑？）\n");
                fclose(g_report);
                g_report = nullptr;
            }
            if (g_folded) {
                fclose(g_folded);
                g_folded = nullptr;
            }
            rklog::warn("op-time: 没有捕获到层表（RKNN_LOG_LEVEL 未生效？模型没跑？）");
            return;
        }

        double sum = 0, mn = 1e18, mx = 0;
        for (const auto &fa : g_frame_sums) {
            sum += fa.elapsed_us;
            mn = std::min(mn, fa.elapsed_us);
            mx = std::max(mx, fa.elapsed_us);
        }
        std::vector<double> sorted;
        for (const auto &fa : g_frame_sums) sorted.push_back(fa.elapsed_us);
        std::sort(sorted.begin(), sorted.end());
        const double med = sorted.empty() ? 0 : sorted[sorted.size() / 2];

        char line[512];
        rklog::info("op-time: " + std::to_string(frames) + " 帧, " +
                    std::to_string(g_ops.size()) + " 种算子");
        snprintf(line, sizeof(line),
                 "op-time: 每帧层耗时合计 中位 %.1f us, 最小 %.1f, 最大 %.1f", med, mn, mx);
        rklog::info(line);

        // 按总耗时排序
        std::vector<std::pair<std::string, op_agg>> rank(g_ops.begin(), g_ops.end());
        std::sort(rank.begin(), rank.end(), [](const auto &a, const auto &b) {
            return a.second.total_us > b.second.total_us;
        });

        double grand = 0;
        for (const auto &kv : rank) grand += kv.second.total_us;

        if (g_report) {
            fprintf(g_report, "%s", kRule);
            fprintf(g_report, "      Operator Time Consuming Ranking (%ld frames)\n", frames);
            fprintf(g_report, "%s", kRule);
            fprintf(g_report, "%-18s %-12s %-13s %-13s %-13s %-14s %s\n",
                    "OpType", "CallNumber", "CPUTime(us)", "GPUTime(us)",
                    "NPUTime(us)", "TotalTime(us)", "TimeRatio(%)");
            fprintf(g_report, "%s", kRule);
            double tc = 0, tg = 0, tn = 0, tt = 0;
            for (const auto &kv : rank) {
                const op_agg &a = kv.second;
                double ratio = grand > 0 ? a.total_us * 100.0 / grand : 0;
                fprintf(g_report, "%-18s %-12ld %-13.1f %-13.1f %-13.1f %-14.1f %.2f\n",
                        kv.first.c_str(), a.calls, a.cpu_us, a.gpu_us, a.npu_us,
                        a.total_us, ratio);
                tc += a.cpu_us; tg += a.gpu_us; tn += a.npu_us; tt += a.total_us;
            }
            fprintf(g_report, "%s", kRule);
            fprintf(g_report, "%-18s %-12s %-13.1f %-13.1f %-13.1f %-14.1f\n",
                    "Total", "", tc, tg, tn, tt);
            fprintf(g_report, "%s", kRule);
            write_report_model_section(g_report);
            fclose(g_report);
            g_report = nullptr;
        }
        if (g_folded) {
            fflush(g_folded);
            fclose(g_folded);
            g_folded = nullptr;
        }

        for (size_t i = 0; i < rank.size() && i < 8; ++i) {
            const auto &kv = rank[i];
            double ratio = grand > 0 ? kv.second.total_us * 100.0 / grand : 0;
            snprintf(line, sizeof(line),
                     "op-time top%zu: %-14s calls=%-5ld %9.1f us  %5.1f%%  (cpu %.1f / npu %.1f)",
                     i + 1, kv.first.c_str(), kv.second.calls, kv.second.total_us, ratio,
                     kv.second.cpu_us, kv.second.npu_us);
            rklog::info(line);
        }
        rklog::info("op-time: 明细 " + g_report_path);
        rklog::info("op-time: 火焰图数据 " + g_folded_path +
                    "（flamegraph.pl 或 tools/flamegen.py 可直接转 SVG）");
    }
}

const rkmodel::info &model_info()
{
    return g_model;
}

}  // namespace rkoplog
