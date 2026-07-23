#pragma once
#include <iostream>
#include <stdio.h>
#include <assert.h>
#include <thread>
#include <unordered_map>
#include <algorithm>
#include "ObjectPool.h"


static const int NFREELIST = 208;
static const int MAX_BYTES = 1024 * 256;  //一次允许申请的最大内存空间
static const int NPAGES = 129;            //设置为 128 + 1 是为了使数组下标与页数对齐
static const int PAGE_SHIFT = 13;         //假设系统中一页的内存大小为 2^13 Bytes

#ifdef __LP64__
    typedef long long PAGE_ID;
#else
    typedef size_t PAGE_ID;
#endif

#include <sys/mman.h>   // mmap, munmap
#include <unistd.h>     // sysconf
#include <cstddef>      // size_t
#include <stdexcept>    // std::bad_alloc

inline static void* SystemAlloc(size_t kpage) {
    // 获取系统页大小（假设为 8192，即 1 << 13）
    // 如果 kpage 已经是"页数"，直接计算总字节数
    size_t size = kpage << PAGE_SHIFT;  // 假设一页 = 8192 = 2^13
    
    // MAP_ANON: 匿名映射（不关联文件）
    // MAP_PRIVATE: 私有映射
    // PROT_READ | PROT_WRITE: 可读可写
    void* ptr = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANON, -1, 0);
    
    if (ptr == MAP_FAILED) {
        throw std::bad_alloc();
    }
    
    return ptr;
}

// 释放时对应使用 munmap，而不是 free
inline static void SystemFree(void* ptr, size_t kpage) {
    size_t size = kpage << PAGE_SHIFT;
    munmap(ptr, size);
}



//返回节点中指向下一节点地址的 _next
static void*& ObjNext(void* ptr)
{
    return *(void**)ptr;
}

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
        _size--;
        return obj;
    }

    void PopRange(void*& start, void*& end, size_t n)
    {
        assert(_size >= n);
        start = _freelist;
        end = start;
        
        for (int i = 0; i < n - 1; i++)  //因为 start 本身就是一块空间，所以再取 size - 1 次即可
        {
            end = ObjNext(end);
        }
        _freelist = ObjNext(end);
        ObjNext(end) = nullptr;
        _size -= n;
    }

    bool Empty()
    {
        return _freelist == nullptr;
    }

    size_t& MaxSize()
    {
        return _maxSize;
    }

    size_t& Size()
    {
        return _size;
    }
private:
    void* _freelist = nullptr;
    size_t _maxSize = 1;
    size_t _size = 0;
};

class SizeClass
{
public:
    // 整体控制在最多10%左右的内碎⽚浪费
    // [1,128]               8 byte对⻬       freelist[0,16)
    // [128+1,1024]          16 byte对⻬      freelist[16,72)
    // [1024+1,8*1024]        128 byte对⻬     freelist[72,128)
    // [8*1024+1,64*1024]     1024 byte对⻬    freelist[128,184)
    // [64*1024+1,256*1024]  8*1024 byte对⻬  freelist[184,208)

    static inline size_t _RoundUp(size_t bytes, size_t align)
    {
        return (((bytes) + align - 1) & ~(align - 1));
    }

    //根据字节大小返回对齐之后的结果
    static inline size_t RoundUp(size_t bytes)
    {
        if (bytes <= 128)
        {
            return _RoundUp(bytes, 8);
        }
        else if (bytes <= 1024)
        {
            return _RoundUp(bytes, 16);
        }
        else if (bytes <= 8 * 1024)
        {
            return _RoundUp(bytes, 128);
        }
        else if (bytes <= 64 * 1024)
        {
            return _RoundUp(bytes, 1024);
        } 
        else if (bytes <= 256 * 1024)
        {
            return _RoundUp(bytes, 8 * 1024);
        }
        else
        {
            return _RoundUp(bytes, 1 << PAGE_SHIFT);
        }
    }
    
    static inline size_t _Index(size_t bytes, size_t align_shift)
	{
		return ((bytes + (1 << align_shift) - 1) >> align_shift) - 1;
	}

    static inline size_t Index(size_t bytes)
    {
        //断言申请的空间是否大于 256 KB
        assert(bytes <= MAX_BYTES);
        //每个对齐数自由链表的个数
        static int group_array[4] = {16, 56, 56, 56};
        if (bytes <= 128)
        {
            return _Index(bytes, 3);
        }
        else if (bytes <= 1024)
        {
            return _Index(bytes - 128, 4) + group_array[0];
        }
        else if (bytes <= 8 * 1024)
        {
            return _Index(bytes - 1024, 7) + group_array[0] + group_array[1];
        }
        else if (bytes <= 64 * 1024)
        {
            return _Index(bytes - 8 * 1024, 10) + group_array[0] + group_array[1] + group_array[2];
        }
        else if (bytes <= 256 * 1024)
        {
            return _Index(bytes - 64 * 1024, 13) + group_array[0] + group_array[1] + group_array[2] + group_array[3];
        }
        else
        {
            assert(false);
        }
        
        return -1;
    }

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

    static size_t NumMovePage(size_t size)  //传入的参数为要申请的字节数
    {
        size_t num = NumMoveSize(size);   
        size_t npage = num * size;

        npage >>= PAGE_SHIFT;
        
        if (npage == 0)
            npage = 1;    //不满一页补到一页
        return npage;
    }
};

struct Span
{
    PAGE_ID _pageId = 0;  //大块内存起始页的页号
    size_t _n = 0;        //页的数量
    
    Span* _prev = nullptr;      //双向链表的结构
    Span* _next = nullptr;

    size_t _objSize = 0;          //分割的小对象的大小
    size_t _useCount = 0;        //切好的小块内存，分配给 threadcache 的数量
    void* _freelist = nullptr;   //切好的小块内存的自由链表
    bool _isUse = false;         //是否在被使用
};

class SpanList
{
public:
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
    void Insert(Span* pos, Span* newSpan)
    {
        assert(pos);     //使用 assert 断言，提高调试效率
        assert(newSpan);
        newSpan->_prev = pos;
        newSpan->_next = pos->_next;
        pos->_next->_prev = newSpan;    //踩坑，链表插入顺序搞反
        pos->_next = newSpan;
    }

    bool Empty()
    {
        return _head->_next == _head;  //数据结构中链表的知识点
    }

    Span* PopFront()
    {
        Span* spanPop = _head->_next;
        Erase(spanPop);
        return spanPop;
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
    static ObjectPool<Span> _spanPool_SpanList; //定长内存池
};
