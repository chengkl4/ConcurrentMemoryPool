# 高并发内存池 - 基准测试前对于项目 BUG 的修正
本来计划在上一章进行基准测试，但测试时产生了崩溃，修改了一处 BUG。

所以我们先将 BUG 修正，然后再正式开始基准测试。

---

在 BenchMark 环节中，专门设计了随机内存大小申请场景，但是发生了崩溃。

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17843568513394.jpg)

观察到是在 PageCache.cpp 中第 86 行，深入文件中查找：

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17843569963921.jpg)

是页号与 Span 地址映射函数内，assert 断言出现的错误。

为什么会产生这个错误呢？在 Page Cache 层中，似乎将所有分配出去的 Span 都记录在了哈希表中，按理不会发生这样的错误，先继续往上调试。

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17843574917237.jpg)

这次很幸运，在 Central Cache 层产生了报错，这样我们就可以查看哈希桶去观察页号是否合法被分配。

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17843581868675.jpg)

在 Page Cache 层中，报错的空间页号对应为 534141
![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17843582316086.jpg)

在 Central Cache 层对应的哈希桶桶号为 25，先去哈希桶中查看页号是否合法。

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17843583255918.jpg)

在哈希桶中查查找后，可以看到页号是合法的，534140 是起始页号，Span 的页大小为 18 页，覆盖了 534141，所以空间是合法的，这没有问题，但为何没有在哈希表中出现呢，继续往下追踪。

>这里由于 VsCode 默认调试器无法查看 unordered_map 内部结构，需要修改，所以调试中断，重新开始调试后，要查找的页号为 536329

![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17843593210728.jpg)

可以看到 546329 确实没有出现在哈希表结构中，由 546327 直接跳跃到了 546392
![](https://chengkl4-1396825551.cos.ap-shanghai.myqcloud.com/2026/07/18/17843594646991.jpg)

甚至 546327 归属的 Span 和 536329 毫无关系，在哈希表中 536329 完完全全是一个没有任何信息的黑户！

意识到问题一定出在哈希表操作中，因为空间的开辟是合法的，只是它未在哈希表中出现，最终在进过漫长的 Page Cache 层函数排查后，锁定了错误：

在 NewSpan 函数中，当某个桶不为空成立时，是这么写的：

```cpp
if (!_spanLists[k].Empty())
    {
        Span* spanK = _spanLists[k].PopFront();  //猜的第三个坑，没有加上 [k]    
        return spanK;
    }
```

观察出来什么了么？没有进行哈希表插入，所以导致了黑户的情况，修正后的代码：

```cpp
    if (!_spanLists[k].Empty())
    {
        Span* spanK = _spanLists[k].PopFront();  //猜的第三个坑，没有加上 [k]
        
        for (int i = 0; i < spanK->_n; i++)
        {
            _idSpanMap[spanK->_pageId + i] = spanK;  //终极大坑，直接返回了，没有在哈希表中更新
        }
        
        return spanK;
    }
```

在将此问题修复后，在多线程情况下测试多次仍无报错，基本可以认为项目无大问题，下篇文章将进行性能测试，并说明性能瓶颈，我们下期再见👋。