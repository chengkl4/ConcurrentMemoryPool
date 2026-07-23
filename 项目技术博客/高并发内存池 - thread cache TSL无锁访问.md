# 高并发内存池 - thread cache TSL无锁访问
在已经实现了对齐规则和索引规则后，关于 thread cache 最重要的一部分，无锁访问该如何实现呢？

如果我们将 thread cache 定义为一个全局变量，那么多个线程一定要进行竞争，为了保护临界资源就一定要加锁，这就会导致效率的降低，那么多定义几个呢？

顺着这个思路往下想，我们最终就想到了解决方案：

* **为每个线程分配一个 thread cache**

那就会产生新的问题，进程和线程之间的资源是共享的，一个线程也能看到另一个线程拥有的资源，这样也可能导致安全问题，所以是否有可能让 thread cache 成为每个线程自己的资源呢？不和其他线程共享。

是完全有可能的，在 Linux 学习线程时，线程有独自分配的栈和存储私有变量的空间，只要将资源放入这部分空间即可，在明确解决方法后，就要去查找是否有对应的系统调用可以实现需求，最终解决方法就为 **TSL (Thread Local Storage - 线程局部存储)** 。

* 详细讲解 TSL 的文章：[Thread Local Storage（线程局部存储）TLS](https://zhuanlan.zhihu.com/p/142418922)

如此便不用添加锁，资源也不再是临界资源，大大提高了效率。

**下面正式进入代码编写阶段：**

在这里书接上回，先处理没有实现的判断自由链表为空函数，十分简单，只需判断 `FreeList` 中的 `_freelist` 是否为空指针就可以，如果有可以释放的空间，那表头一定不为空。

```cpp
bool Empty()
{
    return _freelist == nullptr;
}
```

接下来实现无锁访问的逻辑，核心就是：

* **让每个线程都有自己的 thread cache**

所以要让每个线程首先拥有一个指向 thread cache 的指针，我们在 `ThreadCache.h` 中添加 TSL 变量：

```cpp
extern thread_local ThreadCache* pTLSThreadCache;
```
在 `ThreadCache.cpp` 中进行初始化：

```cpp
thread_local ThreadCache* pTLSThreadCache = nullptr;
```

那此时便有新的问题要思考清楚：

* **是在线程创建时为其创建 thread cache，还是在其第一次调用函数分配内存的时候，再为其创建 thread cache 呢？**

对于编程策略可以参考成熟的商业产品，它们采用的方法大都兼具效率和容错，在 Linux 的内存加载中，有**懒加载**机制；在跳转动态库函数时，也不会先将所有的函数加载至 GOT 表中，而是采用**延时绑定**机制，所以显而易见地，我们也采用一种 **“懒创建”** 机制。

在这个问题思考清楚后继续明晰下一个问题：

* **pTLSThreadCache 和 thread cache 是什么关系？**

`pTLSThreadCache` 是一个指向 thread cache 的指针，且语法规定它不是类内成员，所以是一种上层和下层的关系，所以我们基于 `pTLSThreadCache` 指针的操作不能和 thread cache 在一层中，我们需要新开一个文件，命名为 `ConcurrentAlloc.h`。

现阶段文件结构：

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17803120751288.jpg)

接下来处理编程逻辑：

我们将 `pTLSThreadCache` 初始化的值设为了 `nullptr`，所以线程第一次调用函数分配内存时，
指针一定为空指针，此时我们便创建 `ThreadCache` 对象，将指针指向它；如若不为空指针，那便正常分配内存。释放内存的编程逻辑大同小异，不做详细讲解，详见代码实现。

代码实现：

```cpp
#pragma once
#include "Comm.h"
#include "ThreadCache.h"

static void* ConcurrentAlloc(size_t size)
{
    if (pTLSThreadCache == nullptr)
    {
        pTLSThreadCache = new ThreadCache;
    }

    return pTLSThreadCache->Allocate(size);
}

static void ConcurrentFree(void* ptr, size_t size)
{
    assert(pTLSThreadCache);
    pTLSThreadCache->Deallocate(ptr, size);
}
```

至此我们已经编写完一定的代码，按照模块进行测试是编程的好习惯，所以可以基于目前所实现的模块，进行综合测试。

在测试之前，一些现阶段只声明没实现，却在某些部分调用的函数，在函数体实现中先返回空指针，或者实现直接为空代码块即可，具体按照返回值进行区分。

例如 `ThreadCache.cpp` 中的：

```cpp
void ThreadCache::Deallocate(void* ptr, size_t size) //归还空间
{

}
void* ThreadCache::FetchFromCentralCache(size_t index, size_t size) //从中心缓存获取数据
{
    return nullptr;
}
```

下一步便是对测试函数的编写：

既然我们对多线程情况进行了特殊优化，尝试用多线程情况测试一下是否线程都有独自的 thread cache，且对齐数和索引下标的计算是否正确，添加一个测试文件 `UnitTest.cpp`。

```cpp
#include "Comm.h"
#include "ConcurrentAlloc.h"
void Alloc1()
{
    for (int i = 0; i < 5; i++)
        void* ptr = ConcurrentAlloc(6);
}

void Alloc2()
{
    for (int i = 0; i < 5; i++)
        void* ptr = ConcurrentAlloc(7);
}

int main()
{
    std::thread t1(Alloc1);
    std::thread t2(Alloc2);

    t1.join();
    t2.join();
}
```

当前文件结构：

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17803128946986.jpg)

调试结果分析：

* 线程 1 ：
![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17803130035007.jpg)
![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17803130376847.jpg)

* 线程 2 ：
![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17803134720109.jpg)
![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17803134293088.jpg)

可以观察到 线程1 和 线程2 的 thread cache 指向的地址确实不同，所以实现了 TSL 无锁编程，同时对于对齐数计算和索引计算的结果也同样正确，到此为止 thread cache 的编写将先告一段落，我们将先进入对于 central cache 的编写中，其中的很多逻辑实现后，我们才能返回来编写 thread cache。








