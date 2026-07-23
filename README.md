# ConcurrentMemoryPool
参考 Google TCMalloc 实现的三层缓存高并发内存池。通过基数树（Radix Tree）替换哈希表移除全局锁，4 线程下性能达系统 malloc 的 2.8 倍。附完整实现与 20 篇技术博客。  A high-performance concurrent memory allocator inspired by TCMalloc, featuring lock-free radix tree page mapping and 3-layer cache architecture. 2.8x faster than malloc in 4-thread benchmark.
