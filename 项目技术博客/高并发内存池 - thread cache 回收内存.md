# 高并发内存池 - thread cache 回收内存
在将申请内存的逻辑走通后，我们进入到**回收内存部分的实现**，首先从 Thread Cache 层开始。

Thread Cache 层**负责回收的函数**是 Deallocate() 接下来讲解它的实现思路。

外部在调用回收函数时，需要传入空间的指针 ptr 与空间的字节大小 size，我们要根据吃 size 的大小确定要归还到哪个自由链表中。

所以现阶段可以将函数实现成如下逻辑：
```cpp
void ThreadCache::Deallocate(void* ptr, size_t size) //归还空间
{
    assert(ptr);  //归还的空间不能为空指针
    assert(size <= MAX_BYTES);  //归还空间的大小不能超过 MAX_BYTES

    size_t index = SizeClass::Index(size);
    _freeList[index].Push(ptr);
}
```

>Push 函数的实现如下（在 Comm.h 中自由链表处添加实现）
>```cpp
>void Push(void* ptr)
>   {
>       ObjNext(ptr) = _freelist;
>       _freelist = ptr;
>       _size++;        //这个 size 前文并未提及，下面会解释
>   }
>```

但是 Thread Cache 层中**不可能一直占据着空间资源，如果自由链表上的空间过多**，应该将它归还到 Central Cache 层中，那么**如何定义归还的条件呢**？

TCMalloc 中有许多实现条件，我们只取其中较为核心的一条，当**自由链表上的空间数大于 MaxSize() 也就是一次申请的最大数量时**，我们将多出的空间归还。

我们**将空间归还函数命名为 ListTooLong()**，将自由链表 list 与空间字节大小 size 传入，此时代码可以实现为：

```cpp
void ThreadCache::Deallocate(void* ptr, size_t size) //归还空间
{
    assert(ptr);  //归还的空间不能为空指针
    assert(size <= MAX_BYTES);  //归还空间的大小不能超过 MAX_BYTES

    size_t index = SizeClass::Index(index);
    _freeList[index].Push(ptr);
 
    if (_freeList[index].Size() >= _freeList[index].MaxSize()) //如果自由链表的长度大于了一次批量申请的数量
    {
        ListTooLong(_freeList[index], size);
    }
}
```

这里的 Size() 暂未在自由链表中实现，并且关于空间资源数量的统计，我们之前也并未实习，所以现在**完善 FreeList 类中的逻辑**。

```cpp
//用于管理一个变量大小的自由链表
class FreeList
{
public:
    void Push(void* ptr)
    {
        ObjNext(ptr) = _freelist;
        _freelist = ptr;
        _size++;
    }

    void PushRange(void* start, void* end, size_t num)
    {
        ObjNext(end) = _freelist;
        _freelist = start;
        _size += num;
    }

    void* Pop()
    {
        void* obj = _freelist;
        _freelist = ObjNext(_freelist);
        return obj;
        _size--;
    }

    bool Empty()
    {
        return _freelist == nullptr;
    }

    size_t& MaxSize()
    {
        return _maxSzie;
    }

    size_t Size()
    {
        return _size;
    }
private:
    void* _freelist = nullptr;
    size_t _maxSzie = 1;
    size_t _size = 0;
};
```

将其完善后，便可以思考 ListTooLong() 中的逻辑如何实现，**要将多余的空间资源取出，然后将其交给 Central Cache 层**，那么在 Thread Cache 这一层所能做的就已经结束了。

我们将 Central Cache 中归还内存的函数命名为 RealeaseListToSpan()

```cpp
void RealeaseListToSpan(void* start, size_t byte_size);
```
 

代码实现：

```cpp
void ThreadCache::ListTooLong(FreeList& list, size_t size)
{
    void* start = nullptr;
    void* end = nullptr;
    list.PopRange(start, end, list.MaxSize());

    CentralCache::GetInstance()->RealeaseListToSpan(start, size);
}
```

再将上面的代码实现看完后，有一点需要讲解，这里**为什么不用将 end 也传入呢**，因为 end 指向的下一个空间为 nullptr，所以在函数中直接判断即可，

>PopRange 的实现如下（在 Comm.h 的 FreeList 中实现）
>```cpp
>void PopRange(void*& start, void*& end, size_t n)
>{
>    assert(_size > n);
>    start = _freelist;
>    end = start;
>   
>    for (int i = 0; i < n - 1; i++)  //因为 start 本身就是一块空间，所以再取 size - 1 次即可
>    {
>        end = ObjNext(end);
>    }
>    
>    _freelist = ObjNext(end);
>    ObjNext(end) = nullptr;
>    _size -= n;
>}
>```

到此 Thread Cache 层中内存回收目前阶段所能实现的代码就这么多，在下篇文章我们进入 Central Cache 层中进行实现。