# 高并发内存池 - central cache 核心实现
我们先从 **Span** 和 **SpanList** 开始，此部分代码实现放入 **Comm.h** 中。

```cpp
struct Span
{
    PAGE_ID _pageId = 0;  //大块内存起始页的页号
    size_t _n = 0;        //页的数量
    
    Span* _prev = nullptr;      //双向链表的结构
    Span* _next = nullptr;

    size_t _useCount = 0; //切好的小块内存，分配给 threadcache 的数量
    void* _freelist = nullptr;   //切好的小块内存的自由链表
};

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
    std::mutex _mtu;
};
```

这部分在实现时并没有疑难点与重点，让我们进入下一部分。

将 **central cache** 的雏形写出，并构建为**单例模式**：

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

    static CentralCache _sInst;

    private:
    CentralCache()
    {}

    CentralCache(const CentralCache& Cc) = delete;
    SpanList _spanlists[NFREELIST];   //和 ThreadCache 的自由链表是一一对应的
};
```

对于静态变量的初始化要放在 **.cpp** 文件中，放在头文件中会被多个文件包含，产生编译错误。

实现出 **Central Cache** 的雏形后，我们先回过头来完善 **Thread Cache** 中自由链表不足，需要向 **Central Cache** 申请的 **FetchFromCentralCache** 函数：

当 **Thread Cache** 向 **Central Cache** 申请资源时，返回一个对象就够了么，还是需要多返回几个呢？就像大学生月末生活费不够跟父母要一样，如果这次买瓶水缺 5 块钱要一次，下次吃个饭 15 块钱在要一次，那父母就会不胜其烦，不如直接给你 500 块钱，让你自由分配。

**这里的道理也是一样的**，要返回多个对象，但究竟返回几个呢？2 个、3 个、...、100 个。申请的资源可以是 8 字节，也可以是 128 字节，**难道每次都返回一个固定的数么**？显然不是的，要根据请求资源的大小进行调整，那如何调整呢？这里采用了慢开始调整算法。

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

参数为申请的空间大小，这里使用了 `MAX_BYTES / size` ，限制了 **Thread Cache** 一次向 **Central Cache** 拿取的资源，最多不超过 **MAX_BYTES**，它限制了 **Thread Cache** 单次可拿走的最多资源。

```cpp
void* ThreadCache::FetchFromCentralCache(size_t index, size_t size) //从中心缓存获取数据
{
    //慢开始反馈调节算法
    //一开始不会批量向 central cache 要太多，因为可能会用不完
    //如果你不要这个 size 大小内存需求，那么 batchNum 就会不断增长，直到上限
    //size 越大，一次向 central cache 要的 batchNum 就越小
    //size 越小，一次向 central cache 要的 batchNum 就越大
    size_t batchNum = std::min(SizeClass::NumMoveSize(size), _freeList[index].MaxSize());
    if (batchNum == _freeList[index].MaxSize())
        _freeList[index].MaxSize()++;
    
    void* start = nullptr; //输出型参数
    void* end = nullptr;
    size_t actualNum = CentralCache::GetInstance()->FetchRangeObj(start, end, batchNum, size);
    assert(actualNum > 1);

    if (actualNum == 1)
    {
        assert(start == end);
        return start;
    }
    else
    {
        _freeList[index].PushRange(ObjNext(start), end);  //获取的第一个节点需要返回，不链入自由链表中
        return start;
    }

    return nullptr;
}
```

然后将在这个**最多可以申请的个数**与自由链表装载对象的最多个数进行比较，取较小者为**拿取个数**，若较小者为自由链表装载对象的最多个数，那么使它递增，下次申请就会申请更多对象，直到触及天花板。
* **慢开始**：取两者中的较小者，不会一开始取很多。
* **反馈调节**：是能装载的个数递增，从而下次可以申请更多对象。

在得出申请个数后便是申请资源，跳转至 **Central Cache** 层。

在 **Central Cache** 实现返回资源，需要两个函数：

```cpp
//返回自由链表
size_t FetchRangeObj(void*& start, void*& end, size_t batchNum, size_t size);
//找出一个自由链表不为空的 Span，去返回资源
Span* GetOneSpan(SpanList& list, size_t size);
```

在 **Central Cache** 层中，资源在 **Span** 的自由链表中，所以要找出一个仍有**空闲资源**的 **Span** 才可进行资源分配。

```cpp
Span* CentralCache::GetOneSpan(SpanList& list, size_t size)
{
    return nullptr;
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
**GetOneSpan** 的实现逻辑与上层 **Page Cache** 有关，所以暂时先不实现。

在 **FetchRangeObj** 的实现中，注意**桶锁**，然后便没有什么疑难点，读懂代码即可。

在已经完善了上述函数后，回过头看 **FetchFromCentralCache** 函数：

```cpp
void* ThreadCache::FetchFromCentralCache(size_t index, size_t size) //从中心缓存获取数据
{
    //慢开始反馈调节算法
    //一开始不会批量向 central cache 要太多，因为可能会用不完
    //如果你不要这个 size 大小内存需求，那么 batchNum 就会不断增长，直到上限
    //size 越大，一次向 central cache 要的 batchNum 就越小
    //size 越小，一次向 central cache 要的 batchNum 就越大
    size_t batchNum = std::min(SizeClass::NumMoveSize(size), _freeList[index].MaxSize());
    if (batchNum == _freeList[index].MaxSize())
        _freeList[index].MaxSize()++;
    
    void* start = nullptr; //输出型参数
    void* end = nullptr;
    size_t actualNum = CentralCache::GetInstance()->FetchRangeObj(start, end, batchNum, size);
    assert(actualNum > 1);

    if (actualNum == 1)
    {
        assert(start == end);
        return start;
    }
    else
    {
        _freeList[index].PushRange(ObjNext(start), end);  //获取的第一个节点需要返回，不链入自由链表中
        return start;
    }

    return nullptr;
}
```

刚才许多的不解便就此解开，**Central Cache** 的核心实现到此结束。

后续我们还会对 **Page Cache** 进行讲解，当 **Page Cache** 的核心部分实现后，才可以回过头来对 **Central Cache** 的部分进行完善和补全，这部分和 **Thread Cache** 是相似的。