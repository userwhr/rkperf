#ifndef RKPERF_OPLOG_H
#define RKPERF_OPLOG_H

#include <string>

#include "rkmodel.h"

// 运行时日志采集（默认开启；--op-time 时额外产出逐层算子报表）
//
// 原理：把子进程的 stdout 接到管道上，一边原样转发，一边解析 librknnrt 的日志：
//   RKNN_LOG_LEVEL>=3（默认模式）:
//     allocated memory / Total Weight Memory Size / Total Internal Memory Size
//     -> 模型内存占用（口径同 rknn.eval_memory）
//     Feature Tensor / Const Tensor Information Table
//     -> 由卷积权重形状 + 输出特征形状计算 MACs / 2×MAC 算力
//   RKNN_LOG_LEVEL>=4（--op-time）:
//     额外解析每次 rknn_run 的 "Network Layer Information Table"
//     -> ops_report.txt 逐层报表 + 火焰图数据，并用层表精确统计算力
//
// 默认模式只把日志级别提到 3：只在 init 阶段打表，不会像 level 4 那样每帧打层表，
// 所以不会像 --op-time 那样把 run 时间抬高 8~11%。
namespace rkoplog {

// 建管道；op_time 为 true 时打开并写好 ops_report.txt / folded 文件。
// 返回 false 表示管道/报表不可用（子进程 stdout 保持原样）。
bool setup(const std::string &report_path, bool op_time);

// 子进程 fork 之后、exec 之前调用：拿到要 dup2 到 STDOUT_FILENO 的 fd。
int child_fd();

// 父进程：关掉写端、起读线程。必须在放行子进程（SIGCONT）之前调用。
void start();

// 收尾：停读线程、写统计、关 csv。可以重复调用。
void finish();

bool enabled();

// 解析到的模型内存/算力信息（finish() 之后读取）
const rkmodel::info &model_info();

}  // namespace rkoplog

#endif  // RKPERF_OPLOG_H
