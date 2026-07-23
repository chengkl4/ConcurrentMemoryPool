# 高并发内存池项目 - 项目概述

项目链接： [高并发内存池项目](https://gitee.com/cheng-ziqi0912/project-practice-code)

> **基于 Google TCMalloc 设计思想，学习并实现的一个 C++ 高并发内存池，在多线程场景下性能达到系统 malloc 的 2.8~8.3 倍。**

---

## 一、项目简介

在现代多核多线程的开发环境中，频繁的内存申请与释放在高并发场景下会产生激烈的锁竞争，成为系统性能的核心瓶颈。虽然标准库的 `malloc` 本身已经非常优秀，但 Google 的 TCMalloc（Thread-Caching Malloc）通过精巧的分层架构设计，在多线程高并发场景下更具优势。

本项目以 **TCMalloc 为原型**，参考其设计文档与源码，同时结合课程所学知识，实现了一个适用于多线程环境的高并发内存池，核心目标包括：

- **性能**：在多线程场景下超越系统 `malloc/free` 的性能表现；
- **无锁化**：通过 Thread-Local Storage 和基数树无锁读，最大程度消除锁竞争；
- **内存碎片优化**：通过 Span 管理和页合并机制，有效控制内碎片与外碎片。

**最终成果**：经过基数树替换优化后，在 4 线程 × 100K 次分配释放的测试中，总耗时仅为系统 malloc 的约 **50%**（快约 **2.8 倍**）；在 16 线程高并发场景下，加速比高达 **8.27 倍**。

---

## 二、整体架构

内存池采用**三层缓存架构**，每一层有明确的职责分工：

```
┌──────────────────────────────────────────┐
│              用户接口                      │
│     ConcurrentAlloc / ConcurrentFree      │
├──────────────────────────────────────────┤
│           Thread Cache (线程缓存)          │
│   ● 每个线程独享，TLS 无锁                 │
│   ● 管理 ≤ 256KB 的小对象                  │
│   ● 208 个自由链表，按对齐规则分桶           │
├──────────────────────────────────────────┤
│         Central Cache (中心缓存)           │
│   ● 全局单例，所有线程共享                  │
│   ● 按 Span 管理内存块                     │
│   ● 桶锁细粒度并发控制                      │
├──────────────────────────────────────────┤
│          Page Cache (页缓存)               │
│   ● 全局单例，管理以页为单位的 Span          │
│   ● 1~128 页哈希桶，支持 Span 分割与合并     │
│   ● 页号映射（基数树实现无锁读）              │
├──────────────────────────────────────────┤
│            操作系统 (mmap)                 │
│   > 128 页的大对象直接走 OS                  │
└──────────────────────────────────────────┘
```

### 2.1 Thread Cache（线程缓存）

- **定位**：最底层，离用户最近，负责大部分高频小对象请求。
- **核心设计**：每个线程持有一个 **TLS（Thread Local Storage）** 独占的 `ThreadCache` 实例，线程在申请/释放内存时无需加锁。
- **内部结构**：208 个自由链表组成的哈希桶，通过**对齐规则**将请求大小映射到桶索引，实现 O(1) 的分配与回收。
- **慢启动反馈调节**：向 `CentralCache` 批量获取内存时，初始数量较小，随着需求增长逐步增加，避免单线程囤积过多资源。

### 2.2 Central Cache（中心缓存）

- **定位**：中间枢纽层，承接 `ThreadCache` 的批量请求，向 `PageCache` 批量申请 Span。
- **核心设计**：全局单例，数据结构与 `ThreadCache` 保持映射一致（208 个桶），但桶内存储的不是自由链表，而是 **SpanList**（Span 的双向循环链表）。
- **桶锁机制**：由于不同线程可能访问不同大小类的桶，因此不需要全局锁，只需**按桶加锁**（208 把独立的 `std::mutex`），大幅降低锁竞争粒度。
- **Span 生命周期管理**：Span 内的 `_useCount` 追踪分配出去的对象数，当降为 0 时说明该 Span 已完全空闲，归还给 `PageCache` 进行合并回收。

### 2.3 Page Cache（页缓存）

- **定位**：最上层，负责以**页**为单位向 OS 申请/归还内存，是 Span 的最终管理者。
- **核心设计**：全局单例，按 Span 的页数（1~128 页）分桶，支持：
  - **Span 分割**：当小页 Span 不足时，从大页 Span 切割出所需大小；
  - **Span 合并**：空闲 Span 归还时，自动与前后相邻的空闲 Span 合并，减少外部碎片；
  - **直接向 OS 申请**：当所有桶都为空时，通过 `mmap` 申请最大 128 页的内存块。
- **页号映射**：维护 `页号 → Span*` 的映射关系，供释放时反查对象所属 Span。最初使用 `std::unordered_map`，后优化为 **TCMalloc PageMap3（三层基数树）**，实现**无锁读**，这是性能跃升的关键。

---

## 三、核心技术要点

### 3.1 侵入式自由链表

内存池的核心分配结构是**侵入式自由链表**。不同于 `std::list` 需要额外分配节点，侵入式链表**复用对象本身的内存空间**来存储 `next` 指针，实现零额外开销的内存管理。

```cpp
static void*& ObjNext(void* ptr) {
    return *(void**)ptr;  // 将对象内存的前 8 字节解释为指针
}
```

关键约束：**每个分配的最小单元必须 ≥ `sizeof(void*)`**（64 位下为 8 字节），确保被释放后的对象空间足以存放链表指针。

### 3.2 对齐与索引策略

为了在内存利用率和哈希桶数量之间取得平衡，采用**分区间对齐**：

| 字节范围 | 对齐粒度 | 桶数量 | 最大浪费率 |
|---------|---------|--------|-----------|
| [1, 128] | 8 B | 16 | ~10% |
| (128, 1024] | 16 B | 56 | ~10% |
| (1K, 8K] | 128 B | 56 | ~10% |
| (8K, 64K] | 1 KB | 56 | ~11% |
| (64K, 256K] | 8 KB | 24 | ~11% |

合计 **208 个自由链表桶**，将内碎片浪费率控制在约 10%。

### 3.3 大对象处理（> 256KB）

256KB 以上的内存请求不走 `ThreadCache` 和 `CentralCache`，而是**直接从 `PageCache` 按页申请**。PageCache 天然以页为单位管理内存（1~128 页桶），与 "大对象 = 整数页" 的特性完美契合。超过 128 页（1MB）的对象则直接通过 `mmap/munmap` 交由 OS 处理。

### 3.4 Span 合并与外部碎片控制

当某个 Span 的所有对象都被释放后（`_useCount == 0`），Span 会被归还到 `PageCache` 层。此时 `PageCache` 会**自动查找前后相邻的空闲 Span 进行合并**，将多个小 Span 合并为大 Span，有效减少外部碎片。

### 3.5 定长内存池（ObjectPool）

为避免 `new` 操作与内存池自身形成递归依赖（`new → 内存池 → new → ...`），项目中使用自实现的**定长内存池 `ObjectPool`** 来分配 `Span`、`ThreadCache` 等元数据对象。ObjectPool 以 128KB 为批次向系统申请内存（mmap），然后按需切割分配。

### 3.6 释放免传大小的优化

将对象分配时的尺寸 `_objSize` 直接存储在 `Span` 结构中。释放时通过页号查询找到归属的 `Span`，即可获取原始大小，从而实现了与 `free()` 一致的释放接口：`ConcurrentFree(void* ptr)`，无需传入 `size`。

### 3.7 基数树（Radix Tree）无锁读

**这是本项目最关键的优化**。最初 `PageCache` 使用 `std::unordered_map` 维护页号到 Span 的映射，但 `unordered_map` 的 rehash 特性导致即使读操作也必须加全局锁，在基准测试中 **63.7% 的 CPU 时间浪费在锁操作上**，4 线程释放耗时是基数树版本的 4.62 倍。

替换为 **TCMalloc PageMap3（三层基数树）** 后：
- 基数树的骨架（节点数组）**一次性分配后永不改变**，写操作只修改固定槽位的指针值；
- 读操作（`get`）完全是三次指针跳转，无需任何锁保护；
- 实现了真正的**无锁读**，释放路径上的全局锁被彻底消除。

替换后的性能质变：

| 指标 | unordered_map | **PageMap3（基数树）** | 提升 |
|------|:------------:|:------------------:|:----:|
| 4 线程总耗时（100K×10轮） | 6,360 ms | **657 ms（最佳）** | **9.7x** |
| 释放总耗时 | 5,074 ms | **134 ms** | **37.9x** |
| CPU 锁等待占比 | 63.7% | **~5%** | 降低一个数量级 |
| 4 线程 vs malloc 加速比 | 比 malloc 慢 181% | **比 malloc 快 182%** | — |

---

## 四、性能数据

以下数据在 **macOS ARM64（Apple Silicon），Release 模式**下测试得出。

### 4.1 核心基准测试（4 线程 × 10 轮 × 10 万次随机大小分配）

| 版本 | 分配耗时 | 释放耗时 | 总耗时 | vs malloc |
|------|:------:|:------:|:------:|:---------:|
| 系统 malloc | ~994 ms | ~950 ms | ~1,944 ms | 基线 |
| 基础版（unordered_map） | 1,286 ms | **5,074 ms** | 6,360 ms | 慢 181% ❌ |
| **优化版（PageMap3）** | **496 ms** | **134 ms** | **657 ms** | **快 182%** ✅ |

### 4.2 多线程扩展性（vs malloc 加速比）

| 线程数 | 加速比 |
|:-----:|:------:|
| 1 | **6.36x** |
| 2 | **4.86x** |
| 4 | **4.93x** |
| 8 | **5.72x** |
| 16 | **8.27x** |

在所有线程数量下，内存池均显著优于系统 malloc，且在线程数增长时优势进一步扩大。

### 4.3 CPU 时间分布变化（4 线程 5 秒采样）

| CPU 状态 | unordered_map | **PageMap3** |
|---------|:------------:|:----------:|
| MapObjectToSpan 锁等待 | 48.1% | **0%** ✅ |
| 锁释放开销 | ~15.6% | **~2%** ✅ |
| 实际业务工作 | ~31.9% | **~75%** ✅ |

---

## 五、文件结构

```
高并发内存池项目/
├── Comm.h                  # 公共定义：Span、SpanList、FreeList、SizeClass、SystemAlloc
├── ObjectPool.h            # 定长内存池，替代 new 分配元数据
├── ThreadCache.h / .cpp    # 线程缓存层（TLS 无锁、208 自由链表桶）
├── CentralCache.h / .cpp   # 中心缓存层（单例、桶锁、Span 生命周期管理）
├── PageCache.h / .cpp      # 页缓存层（页级 Span 管理、分割合并）
├── PageMap.h               # TCMalloc 基数树（PageMap1/2/3），无锁页号映射
├── ConcurrentAlloc.h       # 对外统一接口 ConcurrentAlloc / ConcurrentFree
├── Profiler.h              # 性能分析工具（计时器、锁竞争追踪、分配计数器）
├── BenchMark.cpp           # 基数树版本基准测试
├── BenchMark_unordered.cpp # 哈希表版本基准测试（对比用）
├── UnitTest.cpp            # 单元测试
└── ProfileBench.cpp        # 性能剖析测试
```

---

## 六、技术博客阅读指南

本项目共撰写了 **19 篇**技术博客，完整记录了从设计到实现、从调试到优化的全过程。建议按以下顺序阅读：

### 📖 第一阶段：架构设计与基础实现

| 序号 | 博客标题 | 核心内容 |
|:---:|--------|---------|
| 1 | [整体框架设计](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20%E6%95%B4%E4%BD%93%E6%A1%86%E6%9E%B6%E8%AE%BE%E8%AE%A1.md) | 三层架构概览、设计动机 |
| 2 | [thread cache](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20thread%20cache.md) | 自由链表、对齐规则、索引策略 |
| 3 | [thread cache TSL 无锁访问](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20thread%20cache%20TSL%E6%97%A0%E9%94%81%E8%AE%BF%E9%97%AE.md) | TLS 机制、懒创建模式、单元测试 |
| 4 | [central cache 结构设计](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20central%20cache%20%E7%BB%93%E6%9E%84%E8%AE%BE%E8%AE%A1.md) | 为什么需要 Span、桶锁设计原理解析 |
| 5 | [central cache 核心实现](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20central%20cache%20%E6%A0%B8%E5%BF%83%E5%AE%9E%E7%8E%B0.md) | 慢启动反馈调节、FetchRangeObj 实现 |
| 6 | [page cache 整体设计](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20page%20cache%20%E6%95%B4%E4%BD%93%E8%AE%BE%E8%AE%A1.md) | 页级管理、为什么需要全局大锁、单例模式（饿汉 vs 懒汉） |
| 7 | [Page Cache 中关于 Span 的获取](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20Page%20Cache%20%E4%B8%AD%E5%85%B3%E4%BA%8E%20Span%20%E7%9A%84%E8%8E%B7%E5%8F%96.md) | NewSpan 完整实现、Span 分割、锁释放时机优化 |
| 8 | [申请内存过程联调](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20%E7%94%B3%E8%AF%B7%E5%86%85%E5%AD%98%E8%BF%87%E7%A8%8B%E8%81%94%E8%B0%83.md) | 野指针问题（Bus Error）、内存垃圾值、lldb 调试技巧 |

### 📖 第二阶段：内存回收与完整闭环

| 序号 | 博客标题 | 核心内容 |
|:---:|--------|---------|
| 9 | [thread cache 回收内存](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20thread%20cache%20%E5%9B%9E%E6%94%B6%E5%86%85%E5%AD%98.md) | ListTooLong、归还条件 |
| 10 | [central cache 回收内存](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20central%20cache%20%E5%9B%9E%E6%94%B6%E5%86%85%E5%AD%98.md) | 页号反查、哈希表映射建立 |
| 11 | [page cache 回收内存](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20page%20cache%20%E5%9B%9E%E6%94%B6%E5%86%85%E5%AD%98.md) | Span 合并、_isUse 标志、前后合并算法 |
| 12 | [释放内存过程联调](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20%E9%87%8A%E6%94%BE%E5%86%85%E5%AD%98%E8%BF%87%E7%A8%8B%E8%81%94%E8%B0%83.md) | useCount 追踪分析、未重新编译的坑、spanN/spanK 混淆 |

### 📖 第三阶段：优化与迭代

| 序号 | 博客标题 | 核心内容 |
|:---:|--------|---------|
| 13 | [使用定长内存池配合脱离使用 new](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20%E4%BD%BF%E7%94%A8%E5%AE%9A%E9%95%BF%E5%86%85%E5%AD%98%E6%B1%A0%E9%85%8D%E5%90%88%E8%84%B1%E7%A6%BB%E4%BD%BF%E7%94%A8%20new.md) | 递归依赖问题、128KB chunk 的工程权衡 |
| 14 | [释放对象时优化为不传对象大小](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20%E9%87%8A%E6%94%BE%E5%AF%B9%E8%B1%A1%E6%97%B6%E4%BC%98%E5%8C%96%E4%B8%BA%E4%B8%8D%E4%BC%A0%E5%AF%B9%E8%B1%A1%E5%A4%A7%E5%B0%8F.md) | _objSize 存储、MapObjectToSpan 线程安全 |
| 15 | [大于 256KB 的大块内存申请问题](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20%E5%A4%A7%E4%BA%8E%20256KB%20%E7%9A%84%E5%A4%A7%E5%9D%97%E5%86%85%E5%AD%98%E7%94%B3%E8%AF%B7%E9%97%AE%E9%A2%98.md) | 分层职责边界、大对象直接走 PageCache/OS |

### 📖 第四阶段：性能分析与关键突破

| 序号 | 博客标题 | 核心内容 |
|:---:|--------|---------|
| 16 | [基准测试前对于项目 BUG 的修正](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20%E5%9F%BA%E5%87%86%E6%B5%8B%E8%AF%95%E5%89%8D%E5%AF%B9%E4%BA%8E%E9%A1%B9%E7%9B%AE%20BUG%20%E7%9A%84%E4%BF%AE%E6%AD%A3.md) | 哈希表 "黑户" Bug、NewSpan 桶命中路径修复 |
| 17 | [基准测试与性能瓶颈分析](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20%E5%9F%BA%E5%87%86%E6%B5%8B%E8%AF%95%E4%B8%8E%E6%80%A7%E8%83%BD%E7%93%B6%E9%A2%88%E5%88%86%E6%9E%90.md) | 释放路径崩盘分析、63.7% 锁浪费、Lock kills scalability |
| 18 | [TCMalloc 基数树（Radix Tree）优化](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E5%82%A8%20-%20TCMalloc%20%E5%9F%BA%E6%95%B0%E6%A0%91%EF%BC%88Radix%20Tree%EF%BC%89%E4%BC%98%E5%8C%96.md) | PageMap1/2/3 原理、骨架不变→无锁读、缓_friendly |
| 19 | [基数树替换实战：从全局锁到无锁读的性能跃升](https://gitee.com/cheng-ziqi0912/project-practice-code/blob/master/%E9%A1%B9%E7%9B%AE%E6%8A%80%E6%9C%AF%E5%8D%9A%E5%AE%A2/%E9%AB%98%E5%B9%B6%E5%8F%91%E5%86%85%E5%AD%98%E6%B1%A0%20-%20%E5%9F%BA%E6%95%B0%E6%A0%91%E6%9B%BF%E6%8D%A2%E5%AE%9E%E6%88%98%EF%BC%9A%E4%BB%8E%E5%85%A8%E5%B1%80%E9%94%81%E5%88%B0%E6%97%A0%E9%94%81%E8%AF%BB%E7%9A%84%E6%80%A7%E8%83%BD%E8%B7%83%E5%8D%87.md) | 完整替换过程、性能数据对比、扩展性分析、延迟分布画像 |

> **推荐阅读路径**：第 1→2→3→4→5→6→7→8→9→10→11→12→13→14→15→16→17→18→19

---

## 七、使用方法

### 编译与运行

```bash
# 编译基准测试（基数树版本）
g++ -std=c++17 -O2 -pthread BenchMark.cpp ThreadCache.cpp CentralCache.cpp PageCache.cpp -o BenchMark

# 运行
./BenchMark

# 编译单元测试
g++ -std=c++17 -O2 -g -pthread UnitTest.cpp ThreadCache.cpp CentralCache.cpp PageCache.cpp -o UnitTest
./UnitTest
```

### API 使用

```cpp
#include "ConcurrentAlloc.h"

// 分配内存（≤ 256KB 走三层缓存，> 256KB 直接从 PageCache 分配）
void* ptr = ConcurrentAlloc(1024);

// 释放内存（无需传入大小，内部自动从 Span 获取）
ConcurrentFree(ptr);

// 多线程示例
std::thread t1([]() {
    void* p = ConcurrentAlloc(128);
    ConcurrentFree(p);
});
std::thread t2([]() {
    void* p = ConcurrentAlloc(512 * 1024);  // 大对象直接走 PageCache
    ConcurrentFree(p);
});
t1.join();
t2.join();
```

### 设计常量

| 常量 | 值 | 含义 |
|------|:--:|------|
| `MAX_BYTES` | 256 KB | Thread/Central Cache 管理上限 |
| `NFREELIST` | 208 | ThreadCache 自由链表桶数量 |
| `NPAGES` | 129 | PageCache 管理的 Span 页数范围（1~128） |
| `PAGE_SHIFT` | 13 | 页大小 = 2^13 = 8 KB |

---

## 八、项目总结与感悟

### 技术收获

1. **分层解耦的重要性**：三层架构各司其职——ThreadCache 负责速度、CentralCache 负责调度、PageCache 负责整合。每一层有不可逾越的设计假设，超出了就交给更合适的层处理，而不是强行适配。

2. **锁不是越多越好，也不是越少越好**：CentralCache 的 208 把桶锁是「好的细粒度锁」，但 PageCache 的全局锁最初被用错了地方（保护高频读）。关键不是锁的数量，而是**锁保护的临界区是否真正需要互斥**。

3. **数据结构的并发语义决定性能上限**：基数树替换哈希表不是「换了个更快的容器」，而是**从数据结构层面改变了并发模型**。当骨架固定不变，读操作天然不需要与写操作互斥。这种思维层面的跃迁，远比微观优化重要。

4. **性能瓶颈总是单点的**：优化了 ThreadCache 的 TLS 无锁、CentralCache 的桶锁细粒度，但 PageCache 的一把全局锁差点让所有努力付诸东流。一个系统的性能，取决于最慢的那个单点，找到它、解决它。

5. **工程常数需要可解释**：128KB ObjectPool chunk、208 个 size class、慢启动算法参数——这些数字并非无法解释，每一个都有明确的工程权衡（系统调用频率、内存浪费率、CPU 缓存友好性），这是从 TCMalloc 等工业实现中沉淀下来的经验。

### 不足与改进方向

- **高线程数（>8）扩展性**：基数树替换后，瓶颈转移到 CentralCache 桶锁和 PageCache 写路径锁，可进一步引入 TransferCache 等机制。
- **跨平台适配**：当前 SystemAlloc 仅适配了 macOS/iOS（mmap），Windows 和 Android 平台待适配。
- **内存归还 OS**：当前 Span 合并后仅在 PageCache 内部缓存，未主动归还 OS，长时间运行可能导致内存水位偏高。
- **更全面的测试覆盖**：需要更多的边界测试、压力测试和内存泄漏检测（已通过 ASan 检测，但可进一步使用 Valgrind 等工具）。

---

## 九、参考资料

- [TCMalloc 源码](https://github.com/google/tcmalloc)
- [TCMalloc 设计文档](https://google.github.io/tcmalloc/design.html)
- [Thread Local Storage（TLS）详解](https://zhuanlan.zhihu.com/p/142418922)
- 侯捷《STL 源码解析》

---

> **这是一个学习型项目，但不止于「学习」——通过亲手实现三层缓存架构、体验从哈希表全局锁到基数树无锁读的完整优化历程，真正理解了 TCMalloc 设计中的每一个工程权衡。从 TLS 无锁到基数树读无锁，从 208 个 size class 的对齐策略到 Span 的前后合并算法，过程中踩过的每一个坑、排查的每一个 Bug，都在回答同一个问题：在多线程高并发的极限压测下，内存分配究竟可以有多快。**
>
> 答案是：**比 malloc 快 8 倍。**

