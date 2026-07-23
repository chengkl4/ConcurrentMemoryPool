# 高并发内存池 - thread cache
我们首先对高并发内存池中最底层的框架 thread cache 进行解析

在 **定长内存池** 的实现中，针对一种固定大小的变量，在申请内存时，效率非常好，所以 thread cache 的设计思路大致延续了定长内存池的设计思路，不过在此之上我们要解决定长内存池的痛点

* **不同大小的类型申请空间**

对于这个问题，先来分析一下，在 **定长内存池** 中分配内存的关键角色就是 **自由链表**，通过自由链表可以快速地分配内存，不用直接从申请的大块空间中切割，但也正是自由链表，导致定长内存池需要固定申请变量的大小，所以解决方法就从这里入手

<u>**增加对应不同字节数变量的自由链表**</u>

如果申请 8 字节数有一个对应的链表，申请 6 字节数的有一个链表，那么这个问题就会得到解决，但是解决一个问题往往会带来新的问题，新的问题就是，难道我们给 256KB 内的所有字节数都设计一个自由链表么，那自由链表的数量将会来到可怕的 ``256 \times 1024 = 262144`` ，所以这是不现实的，对于这个问题，我们采取折中方案

<u>**将自由链表设计的有跨度**</u>

将第一个自由链表对应的变量大小为 8 字节，第二个为 16 字节 ... 依次递增，这样自由链表的数量就不会如此恐怖，而且采用哈希桶的设计方法来实现，索引效率也会非常高，但无奈之举就是会增加内碎片，可能有只需要 10 字节的变量，分给了 16 字节，这是这个解决方法无法避免的问题

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17801130988049.jpg)


# 1.现阶段代码实现
## 1.1 文件结构
![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17801156537698.jpg)

* Comm.h 包含一些常用头文件、以及一些工具类
* ObjectPool.h 之前实现的定长内存池
* ThreadCache.xxx 实现 thread cache
## 1.2 ThreadCache 初步剖析
对于一个内存池的底层来说，必须要具备两个接口

* 申请空间
* 归还空间

```cpp
void* Allocate(size_t size); //根据变量字节数大小申请空间
void Deallocate(void* ptr, size_t size); //归还空间
```

由于会有不同的大小的变量申请空间，所以传入变量的字节数大小是必要的，从这里我们便可窥见 `malloc` 的设计中为什么也需传入变量大小

对于 **ThreadCache** 来说，实现内存的具体操作并不在这一层，而是在自由链表中，对于自由链表，我们还要创建多个，所以我们决定将其设计为一个类，并放在 `Comm.h` 中，在**ThreadCache** 这层中还需对自由链表进行管理，所以我们需要一个管理自由链表的数组 `FreeList _freeList[]` ，这里共需多少个自由链表我们先按下不表，后面会讲到

## 1.3 自由链表初步剖析
对于自由链表来说，要有一个头结点，要实现的接口目前有以下两个：

* 回收空间
* 分配空间

所以整个类就可以被我们如此设计
```cpp
//返回节点中指向下一节点地址的 _next
void*& ObjNext(void* ptr)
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
    }

    void* Pop()
    {
        void* obj = _freelist;
        _freelist = ObjNext(_freelist);
        return obj;
    }
private:
    void* _freelist;
};
```
> 这里讲述一下 \*(void**) 几个思考要点
> 1. 对 `int*` 解引用会得到 `int` 变量，所以对 **二级指针** 解引用会得到 **一级指针** 变量，
> 2. 在 `ObjNext` 函数的返回值处，一定要添加引用，否则返回值属性为右值，不能进行赋值，即使这串地址变量确实指向一处空间

### 1.3.1 自由链表对齐规则设计剖析
首先我们要指定一种对齐规则，首先排除 4 字节对齐，因为在 64位 环境下，指针变量大小为 8 字节，所以我们采用 8 字节对齐方案，其次如果全部采用 8 字节对齐方案，256KB 会产生``256 \times 1024 \div 8 = 32768`` 个自由链表，还是有些多了，通过观察和简化  `tcmalloc` 的对齐，我们采用以下方案

* 字节大小在 [1, 128]               8bytes 对齐     freelist [0, 16)
* 字节大小在 [128 + 1, 1024]        16bytes 对齐    freelist [16, 72)
* 字节大小在 [1024 + 1, 8 * 1024]   128bytes 对齐   freelist [72, 128)
* 字节大小在 [8 * 1024 + 1, 64 * 1024]  1024bytes 对齐  freelist [128, 184)
* 字节大小在 [64 * 1024 + 1, 256 * 1024]  8 * 1024bytes 对齐  freelist [184, 208)

通过这种方法，我们将自由链表的个数压缩到了 208 个，远远少于 32768，其次空间浪费率尽量控制在 10%，比如申请字节数为 129，对齐到 144 字节，浪费率为 ``15 \div 144 = 10.4\%``；申请字节数为 64 * 1024 + 1 字节是，对齐到 73728 字节，浪费率为 ``8191 \div 73728 = 11.1\%``,所以当申请大空间时，浪费也会被控制。所以上层 ThreadCache 管理自由链表数组的个数，就可以填上了现在

在对齐策略制定后，我们便可以开始着手代码设计了，对齐功能应被设计成为一个独立的类 `SizeClass`，且最终被放入 `Comm.h` 头文件中

```cpp
class SizeClass
{
public:
    // 整体控制在最多10%左右的内碎⽚浪费
    // [1,128]                8 byte对⻬       freelist[0,16)
    // [128+1,1024]           16 byte对⻬      freelist[16,72)
    // [1024+1,8*1024]        128 byte对⻬     freelist[72,128)
    // [8*1024+1,64*1024]     1024 byte对⻬    freelist[128,184)
    // [64*1024+1,256*1024]   8*1024 byte对⻬  freelist[184,208)

    static inline size_t _RoundUp(size_t bytes, size_t align)
    {
        return (((bytes) + align - 1) % ~(align - 1));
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
        else  //超出 256KB 的情况
        {
            
        }

        return -1; //仅仅是为了所有路径均有返回值
    }
```
>由于是一个工具类，将其设计为了 static + inline 的模式，这样就可以不用创建对象进行调用

对于 `RoundUp` 函数的设计呢，变量的字节数大小是一定要传入的，要依此进行对齐操作，在函数内部根据划分的区域，进行对应的 `if else` 操作即可，这没什么好说的，有意思的是运算出对齐数的操作

```cpp
static inline size_t _RoundUp(size_t bytes, size_t align)
{
    return (((bytes) + align - 1) % ~(align - 1));
}
```

这里将变量大小和对齐数都传入了，其中的操作值得我们细细品味

**首先先对 `(bytes) + align - 1` 先进行解剖：**

加上一个和为 **对齐数 - 1** 的数，这里作者认为是：如若变量大小不能整除，那么加上了这么一个数，那么一定会经过一个比变量本身大能整除对齐数的数，如果可以整除，那么也不会跳到下一个对齐数

**其次进行了位操作 `& ~(align - 1)`:**

这里为了更能形象解释，我们将 `align` 设为 8，`align - 1` 就为 7，二进制为 `0111`，取反就成为了一个除了第三位，其余位全为 1 的数，然后在于我们第一步得到数进行按位与操作，这里的目的很明显，消除低三位，将第三位全都变为 0 ，这里必须补充一个知识：

* 如若一个数的低 n 位为 0，那么它一定能被 ``2^n`` 整除

有了这个知识，我们就知道，得出来的数字最终一定能被对齐数整除，而且一定大于变量大小，因为加了对齐数 - 1，且这个数一定是离变量大小最近的对齐数，因为就加了一次，所以这个算法非常巧妙。

### 1.3.2 自由链表索引规则剖析
在探明对齐规则后，就应该对索引规则进行设计，我们采用哈希桶的设计思路，根据变量字节数的不同大小，直接索引到对应的桶，所以便可以开始着手代码设计，代码设计在 `SizeClass` 中

```cpp
static inline size_t _Index(size_t bytes, size_t align_shift)
{
    return (((bytes) + (1 << align_shift) - 1) >> align_shift) - 1;  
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
```

对于 Index 函数，设计思路是比较简单的，必须传入的参数有变量大小，根据不同的分区大小，返回对应的自由链表下标，但在这里我们可以做一些简化

根据不同分区，我们是知道分区对应的自由链表个数的，所以创建了一个数组用来记录不同分区的 `freelist` 的个数，用以简便计算 `static int group_array[4] = {16, 56, 56, 56};`，所以这意味着我们只用计算出自由链表是在每个分区中的第几个，然后在加上在自己前面分区的自由链表个数即可，这也是传参并未传入变量的总体大小，而是变量减去分区起始边界大小的原因，简便了计算

有意思的同样为我们如何计算出对应的下标，以及为什么返回值要如此设计

```cpp
static inline size_t _Index(size_t bytes, size_t align_shift)
{
    return (((bytes) + (1 << align_shift)) >> align_shift) - 1;  
}
```
这里的 `bytes` 和`_RoundUp` 函数中的 `bytes` 就有所不同的，传入的是减去分区开始大小后所剩余的字节数，`align_shift` 则是对齐数是 2 的几次幂

**(bytes) + (1 << align_shift) 的意义:**

通过位操作知晓是将 `bytes` 加上一个对齐数，可以理解为将其跨过一个大于 `bytes`，且能整除对齐数的元素，这么做是为了后面的位操作做铺垫

**(第一步结果 >> ailgn_shft) - 1 的意义：**

将第一步得出得出的结果，右移上 `align_shift`，本质就是除以 `align_shift` ，对结果进行向下取整，这里并不用担心向下取整操作会导致分配到不足变量大小的自由链表，因为我们已经在第一步时加上了一个对齐数，就导致一定会越过一个能整除变量大小，且大于变量大小的对齐数，这里其实就是在求这个对齐数是多少，最后 -1，是因为自由链表的下标从 0 开始，这个算法同样非常巧妙，使用了高效的位操作，效率提高。

## 1.3 完善分配空间函数
将对齐策略和索引策略制定好后，便可以开始着手完成 **ThreadCache** 的 `Allocate` 函数，现阶段代码设计如下

```cpp
void* ThreadCache::Allocate(size_t size)
{
    assert(size < MAX_BYTES);
    size_t alignsize = SizeClass::RoundUp(size);
    size_t index = SizeClass::Index(size);

    if (!_freeList[index].Empty())
    {
        return _freeList[index].Pop();
    }
    else
    {
        //从中心缓存获取数据
        return FetchFromCentralCache(index, size);
    }
}
```

先对是否大于 256KB 进行断言，确保不会申请过量的内存，不过后期此逻辑仍需完善，先暂且这么编写，之后便要求得变量大小的对齐数和自由链表索引下标，若自由链表不为空，则直接返回分配空间，若为空时，我们则需向上层 **CentralCache** 进一步获取空间，所以在 **ThreadCache** 中我们还需实现 `FetchFromCentralCache` 函数，关于函数的参数为何如此设计我们先按下不表，关于如何判断自由链表为空的逻辑也暂未实现，一切的谜底都会在后文揭开

