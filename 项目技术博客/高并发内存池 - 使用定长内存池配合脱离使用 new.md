# 高并发内存池 - 使用定长内存池配合脱离使用 new
**高并发内存池项目的最终目的是代替 malloc 和 new**，提高效率，也就是说可能以后我们调用的 `new` 或者 `malloc` 中底层封装的即为我们实现的高并发内存池，不过有一个问题：

高并发内存池中还存在 new 的调用，如果以后我们将 new 的底层替换成内存池时，那么：
```cpp
new -> 内存池 -> 内存池中的 new -> 内存池 -> 内存池中的 new ......
```

所以需要将代码中的 new 进行替换，用**定长内存池**来代替：
```cpp
#pragma once
#include <iostream>

template<class T>
class ObjectPool
{
public:
    T* New()
    {
        T* obj = nullptr;

        //优先将换回来的空间内存进行分配
        if (_freelist != nullptr)
        {
            void* next = *(void**)_freelist;
            obj = (T*)_freelist;
            _freelist = next;
        }
        else
        {
            if (_remainBytes < sizeof(T))
            {
                _memory = (char*)malloc(1024 * 128);
                _remainBytes = 1024 * 128;
                if (_memory == nullptr)
                {
                    throw std::bad_alloc();
                }
            }
            
            obj = (T*)_memory;
            size_t obj_Size = sizeof(void*) > sizeof(T) ? sizeof(void*) : sizeof(T);
            _memory += obj_Size;
            _remainBytes -= obj_Size;
        }
        
        new(obj)T;
        return obj;
    }

    void Delete(T* obj)
    {
        obj->~T();
        *(void**)obj = _freelist;
        _freelist = obj;
    }
private:
    char* _memory = nullptr;
    int _remainBytes = 0;
    void* _freelist = nullptr;
};
```

* **_freelist** 用于回收已经分配的空间，方便再分配
* **_remainBytes** 用于记录剩余的空间字节数
* **_memory** 用于记录可用空间的起始地址

**这里为什么使用定长内存池呢？把申请的空间大小定死会不会造成问题呢？**

这个问题需要 **ObjectPool 的用途**进行分析：
* ObjectPool 只用于分配 Span、ThreadCache 等元数据对象，它们的类型固定、生命周期与内存池绑定。而用户申请的任意大小内存，由三层缓存（Thread-Central-Page）处理。因此 ObjectPool 的'定长'不是缺陷，而是职责分离：它解决'内存池自身的内存从哪来'，三层缓存解决'用户的内存从哪来'。

```cpp
size_t obj_Size = sizeof(void*) > sizeof(T) ? sizeof(void*) : sizeof(T);
```

这里的设计值得细讲一下，如果**申请的空间小于一个指针占有的空间大小时**，此时会直接分配给它一个指针的空间，这其实是**侵入式链表**的要求。

这行代码本质上是在回答一个问题："**一块被释放的对象内存，除了存储对象本身，还要承担什么额外职责**？"

答案是：**它必须能存储一个指针，因为这块内存被释放后，要变成自由链表的一个节点**。

当空间资源被回收后，会被链入自由链表中，执行以下操作：

```cpp
void Delete(T* obj)
{
    obj->~T();
    *(void**)obj = _freelist;
    _freelist = obj;
}
```
* **当对象存活时**（被外部使用），这块内存存储的是 T 的数据。

* **当对象被释放后**（回到内存池），这块内存的前 sizeof(void*) 字节被覆写为链表指针，指向 _freelist 的下一个节点。

这就是**侵入式链表**：链表指针"侵入"到对象内存内部，借用对象的空间来维护链表结构。
>注意 ObjectPool 的 \*(void**)obj 与 ThreadCache 的 ObjNext 是同一套侵入式链表技术：对象死亡后，其内存被 reinterpret_cast 为链表节点。这证明了'复用对象内存存指针'是内存管理领域的通用模式。


**为什么必须保证 obj_Size >= sizeof(void\*)?**

假设你在 64 位系统上（sizeof(void*) = 8），要分配的对象是 char（sizeof(char) = 1），如果没有这个保护，你**会分配 1 字节的空间**。当对象被释放时：

```cpp
*(void**)obj = _freelist;  // 向 obj 指向的 1 字节内存，写入 8 字节的指针值！
```

这会导致严重的**内存越界**：

* 覆写对象后面的 7 字节内存
* 如果后面紧跟着另一个对象，会破坏相邻内存
* 如果后面是内存池的元数据，会导致整个内存池崩溃

所以代码必须保证：**即使对象本身只有 1 字节，我分配的空间也必须至少有 8 字节，这样才能安全地写入一个 next 指针**。

**如果 T 的析构函数不是 POD，会有问题吗？**

```cpp
new(obj)T;      //  placement new，在 obj 地址上构造 T
obj->~T();     //  显式析构
```

这保证了即使 T 有非平凡的析构函数（比如释放了其他资源），对象被归还内存池时也能正确清理。但注意：

* 析构后，obj 指向的内存内容已经未定义（对象生命周期结束）
* 立刻用 *(void**)obj = _freelist 覆写了这块内存
* 这是安全的，因为对象已死，这块内存现在归内存池管理，不再受 T 的语义约束

但如果 T 内部有指针成员指向了外部资源，且析构函数会 delete 它，那么 Delete 的顺序是正确的（先析构释放资源，再把内存挂回链表）。

**为什么申请的空间被定死在了 128KB 而不是其他数值呢？**

128KB 不是数学定理推导出来的"唯一正确解"，而是系统调用开销、内存占用、页对齐和缓存行为之间的一个工程权衡点（sweet spot）。这是从 tcmalloc/jemalloc 等工业实现中沉淀下来的经验常数——它"足够好"，但非"绝对最优"。

**一、128KB 的底层身份：Chunk，不是对象**

先回到 ObjectPool 的工作模式：

```cpp
_memory = (char*)malloc(1024 * 128);  // 申请 128KB 连续内存
_remainBytes = 1024 * 128;
```

ObjectPool 不是每次 New() 都调 malloc，而是**批发式进货**：一次从系统拿 128KB，然后切成小对象（Span、ThreadCache）零售。128KB 是**进货批次大小**，不是**商品大小**。

所以问题变成：为什么批发批次是 128KB？

**二、权衡 1：系统调用频率 vs 内存浪费**

malloc（底层是 mmap/brk）是**系统调用**，涉及用户态/内核态切换、页表映射、内存锁竞争，成本极高。如果 chunk 太小：

| Chunk 大小  | 分配 10000 个 Span（约 48B）需要的 chunk 数 | 系统调用次数 |
| --------- | --------------------------------- | ------ |
| 4KB       | 2500 次                            | 2500   |
| 64KB      | 156 次                             | 156    |
| **128KB** | **78 次**                          | **78** |
| 1MB       | 10 次                              | 10     |

**但 chunk 不是越大越好**。如果程序只需要 100 个 Span，1MB 的 chunk 会浪费 90%+ 的内存（ObjectPool 不会把未使用的内存还给系统）。128KB 在"减少系统调用"和"避免过度占用"之间取了一个中间值——对于中等规模的内存池（管理几百 MB 内存），78 次系统调用完全可以接受，而内存浪费可控。

**三、权衡 2：页对齐的隐性约束**

现代 OS 内存分配以**页（4KB）**为单位。malloc 底层申请的内存，最终也会向上取整到页的整数倍。

```
128KB = 131072 bytes = 32 × 4KB
```

这是一个**干净的页倍数**。如果选 100KB（102400 bytes），底层实际分配 25 页（100KB）还是 26 页（104KB）取决于 malloc 实现，但 128KB 确保**零浪费地填满 32 页**。

**四、权衡 3：元数据对象的数量级估算**

ObjectPool 管理的是内存池的元数据（Span、ThreadCache），不是用户数据。这些对象的数量有明确上限：

* **Span**：假设管理 1GB 内存，页大小 8KB，共 131072 页。如果平均每个 Span 管理 8 页（64KB），则约需 16384 个 Span。每个 128KB chunk 可放约 **2730 个 Span**（128KB / ~48B），总共需要 6 个 chunk——合理。
* **ThreadCache 大小**：约 5KB（208 × 24B），128KB chunk 可放：128KB / 5KB ≈ 25 个 ThreadCache，加上 Span（约 48B）：128KB / 48B ≈ 2700 个 Span

结论：128KB 的 chunk 对 Span 很充裕（2700 个），但对 ThreadCache 只能放 25 个。如果程序有 100 个线程，需要 4 个 chunk 才能满足 ThreadCache 的分配。

如果 chunk 是 4KB，只能放约 85 个 Span，1GB 内存管理需要 193 个 chunk，系统调用太频繁。如果 chunk 是 1MB，能放 2 万多个 Span，但程序启动初期只分配了几十个 Span，大部分内存闲置。

其次对于分配 Thread Cache 时 128KB 是"元数据混合分配"的甜点值：它既能高效服务大量的 Span，也能容纳几十个 ThreadCache，不会过早触发新的 malloc。

128KB 恰好匹配"元数据对象数量级在几千到几万"这个规模。

**五、权衡 4：CPU 缓存的间接友好性**

虽然 128KB 的 chunk 本身不直接决定缓存命中（缓存行是 64B），但连续内存有利于预取（prefetch）：

* ObjectPool 的分配是顺序切割：_memory += obj_Size，对象在物理内存上紧挨着。
* 当遍历 SpanList 或频繁访问 Span 成员时，相邻的 Span 对象很可能落在同一 cache line 或相邻 cache line，被硬件预取。
* 128KB 小于典型 L2 缓存（256KB ~ 1MB），意味着整个 chunk 有机会驻留在 L2 中，减少访存延迟。

>注意：这是间接收益，不是选 128KB 的主因。主因仍是系统调用频率。

**六、为什么不是 64KB 或 256KB？**

| 候选值         | 问题                                                                        |
| ----------- | ------------------------------------------------------------------------- |
| **64KB**    | 对于高并发内存池，元数据分配频率高，64KB 导致 chunk 进货太频繁，系统调用开销占比上升                          |
| **256KB**   | 如果程序是轻量级（只管理几十 MB 内存），256KB 的 chunk 会造成明显的内存闲置，且 `ObjectPool` 不归还空闲 chunk |
| **1MB**     | 适合管理海量元数据（如数据库内核），但对教学/通用内存池太重                                            |
| **4KB/8KB** | 等于一页，完全丧失了"批发"的意义，系统调用次数爆炸                                                |

128KB 是"不大不小"的 Goldilocks 值：比 64KB 少一半系统调用，比 256KB 更省内存，比 1MB 更灵活。

**七、这是 Magic Number，但可解释**

严格来说，128KB 没有数学证明的最优性。如果你管理的是 10GB 内存的存储引擎，chunk 可能应该调到 1MB；如果你管理的是嵌入式设备，chunk 可能应该降到 16KB。
但工程常数的选取逻辑是：
1. 它必须是 2 的幂（方便调试、对齐、估算）
2. 它必须在 "页大小 × 整数" 附近
3. 它必须覆盖"典型场景下元数据对象数量"的 1~2 个数量级
4. 它必须让系统调用频率低于"可感知阈值"（通常 < 100 次启动）

128KB 满足全部四条。它属于"经验参数"——就像 TCP 的慢启动初始窗口、B+ 树的阶数一样，是行业沉淀的结果。


---

所以现在的工作就是要将代码中的所有 new 替换使用定长内存池申请即可，观察项目代码后，锁定使用 new 操作创建对象第笛梵有一下几处：
* page cache 中申请 Span
* SpanList 中头节点申请 Span
* ConcurrentAlloc 中 pTLSThreadCache TLS 的申请
我们一一解决：

**1. page cache 层**

在此层中创建 ObjectPool 对象，替换 new 操作。

```cpp
//PageCache.h PageCache 类中
ObjectPool<Span> _spanPool;

//在函数操作中将
Span* span = new span;
//替换为
Span* span = _spanPool.New();
```

这里内存池与 page cache 共享大锁，且 page cahce 为单例模式，所以不用单独实现锁结果，可以保证线程安全。

**2. SpanList**

这里选择**在 SpanList 类中创建静态定长内存池**，在 Central Cache 中创建会出现头文件相互包含的问题，会使问题变得复杂，这里直接定义类内静态成员变量，可以减轻负担。

```cpp
static ObjectPool<Span> _spanPool_SpanList; //定长内存池
```
但静态成员的初始化不能在 .h 文件中，会出现链接报错，**头文件被多个文件包含时会创建出多个对象**，因为 SpanList 对象是 central cache 的成员对象，所以**将其初始化在 CentralCache.cpp 中**。

```cpp
ObjectPool<Span> SpanList::_spanPool_SpanList;
```
然后将 new 操作替换为内存池中的 New()，再将 delete 替换成内存池中的 Delete()即可：

```cpp
SpanList()
{
    _head = _spanPool_SpanList.New();
    _head->_next = _head;
    _head->_prev = _head;
}

~SpanList()
{
    _spanPool_SpanList.Delete(_head);
}
```

**3. ConcurrentAlloc**

在 ConcurrentAlloc 中，内存池的申请对象变为了 thread cache，这里我们**设计成静态内存池**，如果不为静态，那每个线程都将拥有一个内存池，而**线程中仅仅会申请一个 thread cache** ，这会造成空间的浪费。

```cpp
static ObjectPool<ThreadCache> tcPool; //设置为静态变量，全局只有一个
pTLSThreadCache = tcPool.New();
```

同样的释放操作也需要更改

```cpp
pTLSThreadCache->Deallocate(ptr, size);
```


---
到此本篇文章结束，让我们下期再见👋








