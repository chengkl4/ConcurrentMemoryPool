# 高并发内存池 - page cache 整体设计
这一层来到 **Page Cache**，我们将对其的整体设计进行解析。

首先还是以 **SpanList** 为基本结构，但与 **Central Cache** 有几处不同。

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17830747977939.jpg)

它不再保持和 **Thread Cache** 的映射关系，而是根据 **Span** 中存储的页数进行划分，将有着相同页数大小的 **Span** 划分到了一个 **SpanList**。

将结构明晰后，我们梳理一下**申请内存的逻辑**：
1. 当 **Central Cache** 向 **Page Cache** 申请内存时，**Page Cache** 先检查对应位置有没有 **Span**，如果没有则向更⼤⻚寻找⼀个 **Span**，如果找到则分裂成两个。⽐如：申请的是 4 ⻚ page，4 ⻚ page 后⾯没有挂 **Span**，则向后⾯寻找更⼤的 **Span**，假设在 10 ⻚ page 位置找到⼀个 **Span**，则将 10 ⻚ **page Span** 分裂为⼀个 4 ⻚ **page span** 和⼀个 6 ⻚ **page span**。

2. 如果找到 **_spanList[128]** 都没有合适的 **Span**，则向系统使⽤ mmap、brk 或者是 VirtualAlloc 等⽅式申请 128 ⻚ **page Span** 挂在⾃由链表中，再重复 1 中的过程。

3. 需要注意的是 **Central Cache**和 **Page Cache** 的核⼼结构都是 **Spanlist**的哈希桶，但是他们是有本质区别的，**Central cache** 中哈希桶，是按跟 **Thread Cache** ⼀样的⼤⼩对⻬关系映射的，他的 **Spanlist** 中挂的 **Span** 中的内存都被按映射关系切好链接成⼩块内存的⾃由链表。⽽ **Page Cache** 中的 **Spanlist** 则是按下标桶号映射的，也就是说第 i 号桶中挂的 span 都是 i ⻚内存。

**释放内存**：

1. 如果 **Central Cache** 释放回⼀个 **Span**，则依次寻找 **Span** 的前后 **Page id** 的没有在使⽤的空闲 **Span**，看是否可以合并，如果合并继续向前寻找。这样就可以将切⼩的内存合并收缩成⼤的 **Span**，减少内存碎⽚。

---

在讲解完申请内存和释放内存的逻辑后，有几个**设计中的要点**，需要重点讲解：

**锁设计在哪里？**

在剖析完申请内存后，会发现，是有多个线程向 **Page cache** 申请内存的可能的，但好像都只是在各自的桶内申请，**所以只需要设计桶锁就够了么**？答案显然是否定的。

问题就在 **Page Cache** 如果桶中没有 **Span** 后，会尝试分割更大的 **Span**，然后将分割完后的 **Span** 放入对应的桶中，这说明申请内存时，并非是桶与桶独立的，而是会产生交集，这样就可能产生**死锁情况**！

假设线程 A 申请 1 页，但 **Page Cache** 的 **SpanList[1]** 为空。它只能去更大的桶找，比如 **SpanList[8]** 里有一个 8 页的 **Span**。

**分割流程**：
* 从 **SpanList[8]** 取出这个 8 页 **Span**
* 切分成 1 页 + 7 页
* 把 1 页返回给上层
* 把剩余的 7 页 挂回 **SpanList[7]**

如果此时只锁 **SpanList[8]** 的桶锁
* 步骤 1 可以安全取出（锁住了）
* 但步骤 4 需要把 7 页挂到 **SpanList[7]**，这需要另一把锁（SpanList[7]._bucketMtx）

此时就会面临两个致命问题
1. **死锁风险**：如果线程 B 同时申请 7 页，发现 **SpanList[7]** 为空，去 **SpanList[8]** 找——两把锁的获取顺序相反，经典死锁。

2. **竞态条件**：即使你用固定顺序加锁避免死锁，"切分过程中"的状态对其他线程是可见的。
看这个时间线：

| 时间 | 线程 A（申请 1 页）                    | 线程 B（申请 7 页）                           |
| -- | ------------------------------- | -------------------------------------- |
| T1 | 拿到 `SpanList[8]` 桶锁，取出 8 页 Span |                                        |
| T2 | 释放 `SpanList[8]` 桶锁（已经取出来了）     |                                        |
| T3 | 开始切分（此时 8 页 Span 已不在任何桶里）       |                                        |
| T4 |                                 | 检查 `SpanList[7]`，为空                    |
| T5 |                                 | 检查 `SpanList[8]`，也为空（因为被 A 取走了）        |
| T6 |                                 | **线程 B 认为系统没有 7 页内存，去向系统申请（brk/mmap）** |
| T7 | 线程 A 切分完，把 7 页挂到 `SpanList[7]`  |                                        |

**结果**：线程 B 白白向 OS 申请了一块新内存，而实际上线程 A 马上就会释放一个 7 页 **Span** 到 **SpanList[7]**。这导致内存碎片增加、系统调用开销翻倍、**Page Cache** 失去了缓存合并的意义。

所以不推荐使用桶锁的底层原因是什么呢？

* **桶锁的粒度太小，无法把"跨桶的切分-迁移"包装成一个原子事务**。

如果可以包装成一个原子事务，就不会出现上述的致命问题，所以对于 **Page Cache** 要设计一把大锁。

---

**Page Cache** 可以采用什么模式设计？
>这里其实算是一个知识点的深入和拓展，借着 **Page Cache** 抛砖引玉出来。

对于一个进程，**Page Cache** 只有一个，不会产生多个，所以可以思考到使用**单例模式**来实现，单例模式有两种实现方法
* **饿汉模式**
* **懒汉模式**

最终我们选择**饿汉模式**，因为选择**懒汉模式**会产生几个较大的问题。

**1. 指令重排问题**

对于 `new PageCache` 一行代码，编译器会将其拆分成三步：
1. **分配内存**
```cpp
_sInst = new PageCache();
```
2. **在内存上构造对象**
```cpp
PageCache* obj = new (raw) PageCache();  // 调用构造函数
```

3. **把地址赋值给指针**
```cpp
_sInst = obj;
``` 

这三个步骤在 C++ 的抽象机器里是有先后顺序的，但编译器和 CPU 为了优化性能，可能把步骤 3 重排到步骤 2 之前。

编译器认为："**new PageCache()** 的返回值最终就是要给 **_sInst** 的，而构造函数里如果没有用到 **_sInst**，那先把地址写进去再执行构造，似乎也没问题？"

于是可能生成这样的机器码：

```asm
1. call operator new      ; 分配内存，地址暂存寄存器 eax
2. mov [_sInst], eax      ; ⚠️ 先把地址写入 _sInst（步骤3提前了！）
3. call PageCache::ctor   ; 调用构造函数（步骤2被延后了）
```

即使编译器没重排，现代 CPU（x86、ARM）为了提高流水线效率，也会乱序执行（Out-of-Order Execution）。只要两个指令没有数据依赖，CPU 可能先执行 **mov [_sInst], eax**，再执行构造函数。

**2. 时序推演问题**
假设有两个线程 A 和 B 同时调用 `GetInstance()`：
> GetInstance() 函数的功能是获取单例模式中对象的地址。

```cpp
static PageCache* GetInstance() {
    if (_sInst == nullptr) {           // 第一次检查（无锁）
        std::lock_guard<std::mutex> lock(_mtx);
        if (_sInst == nullptr) {       // 第二次检查（有锁）
            _sInst = new PageCache();  // 危险区
        }
    }
    return _sInst;
}
```

| 时间  | 线程 A                               | 线程 B                                    |
| --- | ---------------------------------- | --------------------------------------- |
| T1  | 第一次检查：`_sInst == nullptr` ✅        |                                         |
| T2  | 获取锁 `_mtx`                         |                                         |
| T3  | 第二次检查：`_sInst == nullptr` ✅        |                                         |
| T4  | 执行 `new`：**分配内存**                  |                                         |
| T5  | ⚠️ **指令重排：把地址写入 `_sInst`**（构造还没完成） |                                         |
| T6  |                                    | 第一次检查：`_sInst != nullptr` ❌             |
| T7  |                                    | **直接返回 `_sInst`！**                      |
| T8  |                                    | 线程 B 拿到指针，调用成员函数...                     |
| T9  |                                    | 💥 **崩溃！** 对象还没构造完，vtable 未初始化、成员变量是垃圾值 |
| T10 | 调用构造函数完成                           |                                         |

正是因为 **new PageCache()** 不是原子操作，编译器可能重排指令，导致其他线程拿到构造了一半的指针（先赋值地址，再执行构造函数）。

当然由于 C++11 新特性的引入，这个问题已经能用新的方法来解决，但这个问题还是要在此提出，作者觉得这个问题还是很好的，有助于能力的提升。

---

关于 **Page Cache** 的整体框架分析就到此结束了，下面直接展示现阶段可以实现的代码部分，其余部分后续篇章会进行讲解。

**Page Cache.h**
```cpp
#pragma once
#include "Comm.h"

class PageCache
{
public:
static PageCache* GetInstance()
    {
        return &_sInst;
    }

    Span* NewSpan(size_t k); //要的 Span 长度为几页
private:
    std::mutex _pageMtx;         //桶锁在 PageCache 中是行不通的，需要整体上锁
    SpanList _spanLists[NPAGES];

    PageCache()
    {}
    PageCache(const PageCache&) = delete;

    static PageCache _sInst;
};
```
**Page Cache.cpp**
```cpp
#include "PageCache.h"

static PageCache _sInst;
```
静态成员变量的初始化要放在 .cpp 文件中，放入头文件中会被重复包含，引发链接报错。

---

本篇文章到此结束，让我们下篇文章再见👋！

