# 高并发内存池 - Page Cache 中关于 Span 的获取
在上一篇文章中，最终 **Page Cache** 可实现的代码目前如下：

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
在本篇文章中，我们将完善 **Page Cache** 中的部分相关逻辑，使项目进一步推进。

首先我们要回到 **Central Cache** 层中，去填一填我们挖下的坑。

**Central Cache.h**
```cpp
#pragma once
#include "Comm.h"

class CentralCache  //单例模式
{
public:
    static CentralCache* GetInstance()
    {
        return &_sInst;
    }

    size_t FetchRangeObj(void*& start, void*& end, size_t batchNum, size_t size);
    Span* GetOneSpan(SpanList& list, size_t size);

    static CentralCache _sInst;

    private:
    CentralCache()
    {}

    CentralCache(const CentralCache& Cc) = delete;
    SpanList _spanlists[NFREELIST];   //和 ThreadCache 的自由链表是一一对应的
};
```

这是我们已经实现的 **Central Cache** 的头文件，其中 FetchRangeObj() 的整体逻辑我们已经实现完毕：

```cpp
size_t CentralCache::FetchRangeObj(void*& start, void*& end, size_t batchNum, size_t size)
{
    size_t index = SizeClass::Index(size);
    _spanlists[index]._mtu.lock();         //每个桶里都有一个锁，只对桶里的锁进行申请，提高并发效率
    Span* span = GetOneSpan(_spanlists[index], size);
    assert(span);
    assert(span->_freelist);

    //从 span 中获取 batchNum 个对象
    //如果不够 batchNum 个，返回尽量多个
    start = span->_freelist;
    end = start;
    size_t actualNum = 1;     //至少会返回一个对象
    size_t i = 0;
    while (i < batchNum - 1 && ObjNext(end) != nullptr)
    {
        end = ObjNext(end);
        i++;
        actualNum++;
    }
    span->_freelist = ObjNext(end);
    ObjNext(end) = nullptr;

    _spanlists[index]._mtu.unlock();
    return actualNum;
}
```

对于其中的 **GetOneSpan()** 那时我们并未实现，而是说这部分内容需要我们对 **Page Cache** 的整体结构明晰后，才可以进一步实现，那么现在是时候了。

**GetOneSpan()** 函数的核心任务是：
* 在 **SpanList** 中查找 **Span** 在自由链表中是否还有空间可以被分配
    
    * 可分配直接返回
    * 不可分配，向 **Page Cache** 申请 **Span**

所以第一步就是遍历 **SpanList** 判断其中的 **Span** 是否还有可分配的空间。

在设计 **SpanList** 时，我们将其设计为带头循环双向链表，所以实现遍历功能，只需要再添加返回头节点 **Begin()** 和尾节点 **End()**，两个接口即可。

>在这里将 PushFront() 接口也一并带出，后面会提到

```cpp
class SpanList
{
public:
    SpanList()
    {
        _head = new Span;
        _head->_next = _head;
        _head->_prev = _head;
    }
    void Insert(Span* pos, Span* newSpan)
    {
        assert(pos);     //使用 assert 断言，提高调试效率
        assert(newSpan);
        newSpan->_prev = pos;
        newSpan->_next = pos->_next;
        pos->_next = newSpan;
        pos->_next->_prev = newSpan;
    }

    void PushFront(Span* span)
    {
        Insert(Begin(), span);
    }

    Span* Begin() //设计返回头尾指针的结构，是为了实现循环遍历
    {
        return _head->_next;
    }

    Span* End()
    {
        return _head;
    }

    void Erase(Span* pos)
    {
        assert(pos);
        assert(pos != _head);          //不能对头结点进行删除
        pos->_prev->_next = pos->_next;
        pos->_next->_prev = pos->_prev;
    }
private:
    Span* _head;
public:
    std::mutex _mtu; //桶锁
};
```

将接口完善后，我们便可实现 **GetOneSpan()** 以下部分的逻辑：

```cpp
Span* CentralCache::GetOneSpan(SpanList& list, size_t size)
{
    Span* cur = list.Begin();
    while (cur != list.End())
    {
        if (cur->_freelist != nullptr) //如果一个 Span 中仍有空间可以分配，那自由链表一定不为空
            return cur;      
        cur = cur->_next;
    }
}
```

如果此时代码跳出循环，发现 **SpanList** 中已经没有可以再分配的空间时，此时便要向 **Page Cache** 申请 **Span**，关键是**申请大小为几页的 Span 呢**？

这部分内容和之前一样 **TcMalloc** 给了我们一个解决方案：

```cpp
static size_t NumMovePage(size_t size)  //传入的参数为要申请的字节数
{
    size_t num = NumMoveSize(size);   
    size_t npage = num * size;

    npage >>= PAGE_SHIFT;  //PAGE_SHIFT 为页大小为 2 的几次幂
    
    if (npage == 0)
        npage = 1;    //不满一页补到一页
    return npage;
}
```

它利用了之前的 **NumMoveSize()**，此函数限制了一次最多 **Thread Cache** 向 **Central Cache** 申请多少个小空间，个数的多少由小空间的大小决定，空间越大越少，越小越多。

```cpp
//thread cache 一次从 central cache 中获取多少个
static size_t NumMoveSize(size_t size)
{
    if (size == 0)
        return 0;
    
    int num = MAX_BYTES / size;
    
    if (num < 2)
        num = 2;
    if (num > 512)
        num = 512;
    
    return num;
}
```

所以在 **NumMovePage()** 中，利用了这个函数，申请的空间大小 ✖️ **NumMoveSize(size)** 最后得出的结果，再除以一页的空间大小，如果不足一页补为一页，这样就能做到：
* **空间越大的申请的页数越多，空间越小的申请的页数越小**

算法十分巧妙，值得学习。

所以接下来便可以向 **Page Cache** 去申请空间了：

```cpp
Span* CentralCache::GetOneSpan(SpanList& list, size_t size)
{
    Span* cur = list.Begin();
    while (cur != list.End())
    {
        if (cur->_freelist != nullptr) //如果一个 Span 中仍有空间可以分配，那自由链表一定不为空
            return cur;      
        cur = cur->_next;
    }
    
    //此时 Spanlist 已经为空，需要向 PageCache 申请
    Span* newSpan = PageCache::GetInstance()->NewSpan(SizeClass::NumMovePage(size));
}
```

当成功申请出空间后，拿到的 **newSpan** 中的自由链表为空，它的整块大空间并没有被切割过，所以要将其分成小块，填满它自己的自由链表。其中要注意，拿到的 **newSpan** 现在并未插入到 **Central Cache** 对应的哈希桶中，所以也要进行插入操作，用到上面的 **PushFront()**。

```cpp
Span* CentralCache::GetOneSpan(SpanList& list, size_t size)
{
    Span* cur = list.Begin();
    while (cur != list.End())
    {
        if (cur->_freelist != nullptr) //如果一个 Span 中仍有空间可以分配，那自由链表一定不为空
            return cur;      
        cur = cur->_next;
    }
    
    //此时 Spanlist 已经为空，需要向 PageCache 申请
    Span* newSpan = PageCache::GetInstance()->NewSpan(SizeClass::NumMovePage(size));
    //从 PageCache 中获得的是一整个 Span，需要分割成小块塞入自由链表中
    
    char* start = (char*)(newSpan->_pageId << PAGE_SHIFT);  //使用页号去计算 Span 的起始地址
    size_t bytes = newSpan->_n << PAGE_SHIFT;
    char* end = start + bytes;

    newSpan->_freelist = start;
    start += size;
    void* tail = newSpan->_freelist;

    while (start < end)
    {
        ObjNext(tail) = start;
        tail = ObjNext(tail);
        start += size;
    }

    list.PushFront(newSpan);

    return newSpan;
}
```

关于 **GetOneSpan()** 的逻辑讲解完毕，也算是把这个坑填上了，此时我们再回看 **Cantral Cache.cpp** 的内容：

```cpp
#include "CentralCache.h"
#include "PageCache.h"

CentralCache CentralCache::_sInst;

Span* CentralCache::GetOneSpan(SpanList& list, size_t size)
{
    Span* cur = list.Begin();
    while (cur != list.End())
    {
        if (cur->_freelist != nullptr) //如果一个 Span 中仍有空间可以分配，那自由链表一定不为空
            return cur;      
        cur = cur->_next;
    }
    
    //此时 Spanlist 已经为空，需要向 PageCache 申请
    Span* newSpan = PageCache::GetInstance()->NewSpan(SizeClass::NumMovePage(size));
    //从 PageCache 中获得的是一整个 Span，需要分割成小块塞入自由链表中
    
    char* start = (char*)(newSpan->_pageId << PAGE_SHIFT);  //使用页号去计算 Span 的起始地址
    size_t bytes = newSpan->_n << PAGE_SHIFT;
    char* end = start + bytes;

    newSpan->_freelist = start;
    start += size;
    void* tail = newSpan->_freelist;

    while (start < end)
    {
        ObjNext(tail) = start;
        tail = ObjNext(tail);
        start += size;
    }

    list.PushFront(newSpan);

    return newSpan;
}

size_t CentralCache::FetchRangeObj(void*& start, void*& end, size_t batchNum, size_t size)
{
    size_t index = SizeClass::Index(size);
    _spanlists[index]._mtu.lock();         //每个桶里都有一个锁，只对桶里的锁进行申请，提高并发效率
    Span* span = GetOneSpan(_spanlists[index], size);
    assert(span);
    assert(span->_freelist);

    //从 span 中获取 batchNum 个对象
    //如果不够 batchNum 个，返回尽量多个
    start = span->_freelist;
    end = start;
    size_t actualNum = 1;     //至少会返回一个对象
    size_t i = 0;
    while (i < batchNum - 1 && ObjNext(end) != nullptr)
    {
        end = ObjNext(end);
        i++;
        actualNum++;
    }
    span->_freelist = ObjNext(end);
    ObjNext(end) = nullptr;

    _spanlists[index]._mtu.unlock();
    return actualNum;
}
```

会发现其实现在一切都解释的通了，代码逻辑我们十分清晰。

那现在的代码中还有一个我们尚未实现的地方：

```cpp
Span* newSpan = PageCache::GetInstance()->NewSpan(SizeClass::NumMovePage(size));
```

**NewSpan** 函数还未实现，我们只实现了函数声明，所以接下来我们讲解 **NewSpan** 函数的实现逻辑。

**NewSpan** 会先尝试在对应页数大小 Span 的 SpanList 中查找，是否还有剩余的 **Span** 可供分配，所以可以先写出这部分逻辑：

```cpp
Span* PageCache::NewSpan(size_t k)
{
    assert(k > 0 && k < NPAGES);
    //先检查第 k 个桶中是否还有 Span
    if (!_spanLists[k].Empty())
        return _spanLists->PopFront();
}
```

这里的 **PopFront()** 接口需要在 **SpanList** 类中添加，只是简单的节点操作。
>```cpp
>Span* PopFront()
> {
>   Span* spanPop = _head->_next;
>   Erase(spanPop);
>   return spanPop;
>}
>```
>这也恰恰说明了，在完成一个项目时，不要要求一开始就尽善尽美，而是随着不断的深入，如果有需求，我们再实现，不断补充、不断完善。

如果走到代码的最后，说明此时没有剩余的 **Span** 可供分配，此时就要去找是否有**更大页数的** **Span**，可供我们分割，满足我们的需求，所以补充逻辑：

```cpp
Span* PageCache::NewSpan(size_t k)
{
    assert(k > 0 && k < NPAGES);
    //先检查第 k 个桶中是否还有 Span
    if (!_spanLists[k].Empty())
        return _spanLists->PopFront();
    
    //走到这里说明桶中为空，要遍历 Page Cache 是否有大页 Span 可分割
    for (int i = k; i < NPAGES; i++)
    {
        if (_spanLists[i].Empty())    
        {
            Span* spanN = _spanLists[i].PopFront();
            Span* spanK;

            spanK->_pageId = spanN->_pageId;
            spanK->_n = k;
            
            spanN->_pageId += k;
            spanN->_n -= k;

            _spanLists[spanN->_n].PushFront(spanK);
            return spanK;
        }
    }
```
这里设计的非常巧妙，仅仅是对于**页号的变更**与**变化存储页数**，就完成了 **Span** 的分割，最后将分割出的 **Span** 返回，剩余的插入到对应页数的 **SpanList** 中。

此时的代码如果走到最后，说明连大块的 **Span** 都没有，此时 **PageCahe** 就要使用最后的手段了，**向堆申请内存**。

>申请内存时，我们要申请大块内存，因为向系统频繁地申请内存会造成不小的性能消耗，比如用户态、系统态切换，上下文切换，所以最好一次申请比较大块的内存，然后我们自行对内存管理，这样可以减少向系统申请的频率，提高效率。

>就像大学生跟父母要钱一样，如果每天买一瓶水、吃一顿饭都要打一个电话，那父母只会不胜其烦，所以不如一次性向父母拿足够一个月的生活费，自己支配，这样效率就很高。

补上最后的逻辑：

```cpp
Span* PageCache::NewSpan(size_t k)
{
    assert(k > 0 && k < NPAGES);
    //先检查第 k 个桶中是否还有 Span
    if (!_spanLists[k].Empty())
        return _spanLists->PopFront();
    
    //走到这里说明桶中为空，要遍历 Page Cache 是否有大页 Span 可分割
    for (int i = k; i < NPAGES; i++)
    {
        if (_spanLists[i].Empty())    
        {
            Span* spanN = _spanLists[i].PopFront();
            Span* spanK;

            spanK->_pageId = spanN->_pageId;
            spanK->_n = k;
            
            spanN->_pageId += k;
            spanN->_n -= k;

            _spanLists[spanN->_n].PushFront(spanK);
            return spanK;
        }
    }

    //走到这里说明也没有大页 Span，所以此时需要向堆申请空间
    Span* bigSpan = new Span;
    void* ptr = SystemAlloc(NPAGES - 1);      //申请一个最大页数的 Span
    bigSpan->_pageId = (PAGE_ID)ptr << NPAGES;
    bigSpan->_n = NPAGES - 1;

    _spanLists[bigSpan->_n].PushFront(bigSpan);
    
    return NewSpan(k);  //递归调用自己，此时一定有大页 Span 可供分割
}
```

>**SystemAlloc** 的具体实现：（根据不同的系统使用不同的系统接口，以下为 MAC 的实现）
>```cpp
>inline static void* SystemAlloc(size_t kpage) {
>    // 获取系统页大小（通常是 4096，即 1<<12）
>    // 如果 kpage 已经是"页数"，直接计算总字节数
>    size_t size = kpage << PAGE_SHIFT;  // 假设一页 = 4096 = 2^12
>    
>    // MAP_ANON: 匿名映射（不关联文件）
>    // MAP_PRIVATE: 私有映射
>    // PROT_READ | PROT_WRITE: 可读可写
>    void* ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE,
>                     MAP_PRIVATE | MAP_ANON, -1, 0);
>    
>    if (ptr == MAP_FAILED) {
>        throw std::bad_alloc();
>    }
>    
>    return ptr;
>}
>```

所以整个 **NewSpan()** 函数的逻辑都已讲解完毕，可以观察到设计的结构十分巧妙，思路逻辑清晰，安排合理，正如侯捷老师在**《STL 源码解析》**中说的，观摩大家风范的代码，有助于我们提高。

--- 
现在我们思考下一个问题：

**在 **Page Cache** 层中的大锁被申请后，是否需要释放 **Central Cache** 中的桶锁？**

答案是**要释放**！支持不能释放的读者可能会这么想：

* 释放了后，如果别的线程申请资源，一样会没有 **Span** 可供使用，那这样**释放了也完全没有意义**，所以不如不释放，保证前程安全。

但这恰恰忽略了一个重点：
* **只考虑了申请的情况，没有考虑有线程要释放资源的情况。**

不对桶锁进行释放，那线程无法将空间资源释放到 **Span** 中，这样会影响效率。

所以最终的最佳实践是**对桶锁进行释放**，好让 **Central Cache** 可以回收资源，方便别的资源申请。

所以优化后的代码如下：
```cpp
Span* CentralCache::GetOneSpan(SpanList& list, size_t size)
{
    Span* cur = list.Begin();
    while (cur != list.End())
    {
        if (cur->_freelist != nullptr) //如果一个 Span 中仍有空间可以分配，那自由链表一定不为空
            return cur;      
        cur = cur->_next;
    }
    
    //先将 Central Cache 的桶锁解开，其他线程有归还空间的需求
    list._mtu.unlock();
    //此时 Spanlist 已经为空，需要向 PageCache 申请
    PageCache::GetInstance()->_pageMtx.lock();
    Span* newSpan = PageCache::GetInstance()->NewSpan(SizeClass::NumMovePage(size));
    PageCache::GetInstance()->_pageMtx.unlock();
    //从 PageCache 中获得的是一整个 Span，需要分割成小块塞入自由链表中
    
    char* start = (char*)(newSpan->_pageId << PAGE_SHIFT);  //使用页号去计算 Span 的起始地址
    size_t bytes = newSpan->_n << PAGE_SHIFT;
    char* end = start + bytes;

    newSpan->_freelist = start;
    start += size;
    void* tail = newSpan->_freelist;

    while (start < end)
    {
        ObjNext(tail) = start;
        tail = ObjNext(tail);
        start += size;
    }

    list._mtu.lock();
    list.PushFront(newSpan);

    return newSpan;
}
```
首先这里的实现要注意的第一点是：

**1. 对桶锁释放后，在进行涉及桶的操作时，我们还要进行上锁**

```cpp
list._mtu.lock();
list.PushFront(newSpan);
```

**PushFront()** 操作中，设计对桶进行变动，所以要对锁进行申请，**那上面将 **Span** 分割成小块的内存为何用保证线程安全呢**？

因为这一块 **Span** 还未链入哈希桶中，只有申请的线程能看见它，所以它本身就为线程安全的，对它进行分割不用加锁。

这样对于 **GetOneSpan** 的优化，已经全然明晰。

---

