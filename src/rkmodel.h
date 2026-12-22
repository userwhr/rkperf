#ifndef RKPERF_RKMODEL_H
#define RKPERF_RKMODEL_H

#include <cctype>
#include <cstdint>
#include <map>
#include <string>

// 一次采集里解析到的模型信息：
//   memory  —— librknnrt 初始化日志里的权重/内部/DMA 内存分配（口径同 rknn.eval_memory）
//   compute —— 由层形状/权重形状算出的卷积 MACs 与 2×MAC 算力（INT8 OPs / FP16 FLOPs）
namespace rkmodel {

struct memory_info {
    bool valid = false;
    uint64_t weight_bytes = 0;     // Weight Memory
    uint64_t internal_bytes = 0;   // Internal Tensor Memory
    uint64_t other_bytes = 0;      // 其余 DMA/任务/IO 缓冲（total - weight - internal）
    uint64_t total_bytes = 0;      // 运行时 DMA 分配的峰值总计
    // 峰值时刻各个缓冲区的分配大小（name -> aligned size）
    std::map<std::string, uint64_t> buffers;
};

struct compute_info {
    bool valid = false;
    uint64_t macs = 0;             // 卷积/转置卷积 MAC 总数（未乘 2）
    uint64_t ops = 0;              // 2 × macs
    long conv_layers = 0;          // 参与统计的卷积层数（融合/分块后的实际层表条目）
    std::map<std::string, uint64_t> macs_by_dtype;  // dtype -> macs
    std::string source;            // runtime-layer-table / runtime-static-tables
};

struct info {
    memory_info memory;
    compute_info compute;
};

inline std::string dtype_category(const std::string &dtype)
{
    std::string u;
    for (char c : dtype) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        u.push_back((char)toupper((unsigned char)c));
    }
    if (u == "FLOAT16" || u == "FP16" || u == "HALF") return "FP16";
    if (u == "BFLOAT16" || u == "BF16") return "BF16";
    if (u == "FLOAT32" || u == "FLOAT" || u == "FP32") return "FP32";
    if (u == "INT8" || u == "UINT8" || u == "S8" || u == "U8") return "INT8";
    if (u == "INT16" || u == "UINT16") return "INT16";
    if (u == "INT4" || u == "UINT4") return "INT4";
    if (u == "INT32" || u == "UINT32") return "INT32";
    return u.empty() ? std::string("UNKNOWN") : u;
}

inline bool is_float_dtype(const std::string &cat)
{
    return cat.rfind("FP", 0) == 0 || cat.rfind("BF", 0) == 0 ||
           cat.rfind("FLOAT", 0) == 0;
}

inline std::string join_dtype_keys(const std::map<std::string, uint64_t> &m)
{
    std::string out;
    for (const auto &kv : m) {
        if (kv.second == 0) continue;
        if (!out.empty()) out += "+";
        out += kv.first;
    }
    return out;
}

}  // namespace rkmodel

#endif  // RKPERF_RKMODEL_H
