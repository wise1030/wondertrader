#pragma once
#include <signal.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#include <execinfo.h>
#endif
#include "./StackTracer/StackTracer.h"

// F1 信号处理修复:
// 1) 原实现对 SIGSEGV/SIGILL/SIGFPE/SIGBUS 等同步致命信号在 g_exitHandler 置 _to_exit 后正常 return, 内核 rt_sigreturn 恢复原 faulting PC
//    重新执行同一条非法指令 -> 无限信号循环刷屏且不退, 同时主线程已开始半析构对象; 无 g_exitHandler 时调非异步信号安全 exit() 易自死锁。
// 2) 原实现 for(s=1..NSIG) 盲挂所有信号, 把 SIGCHLD/SIGURG/SIGIO/SIGALRM/SIGPROF 等接管并强退, 还尝试 signal(SIGKILL/SIGSTOP)。
// 3) handler 内直接调 std::function/spdlog/demangle 均非异步信号安全, 持锁时重入即死锁。
//
// 现方案:
// - SIGINT/SIGTERM/SIGUSR1/SIGUSR2: 保留原有优雅停机契约 (有 g_exitHandler 时调用置退出标志; 未设回调时恢复 SIG_DFL 解除阻塞重抛, 以原信号死亡而非 _exit(0) 伪装成功);
// - 同步致命信号 (SIGSEGV/SIGILL/SIGFPE/SIGBUS/SIGABRT/SIGSYS/SIGTRAP): 只用 async-signal-safe 的 write + backtrace_symbols_fd 输出到 stderr,
//   恢复 SIG_DFL (配合 SA_RESETHAND/SA_NODEFER) 并 sigprocmask 解除 signum 屏蔽后 kill(getpid(),signum) 重抛, 触发标准信号死亡与 core dump;
//   复核修正: 原 raise(signum) 因 handler 执行期 signum 被自动屏蔽只挂起 pending, 紧接 _exit 导致 100% 不产 core 且 WIFEXITED(非 WIFSIGNALED)!
// - Linux 显式忽略 SIGPIPE (防断连 socket 写直接打死进程); 全局变量与函数加 inline 消头文件 ODR 隐患。

inline TracerLogCallback g_cbSignalLog;
inline ExitHandler g_exitHandler;

namespace wt_signal_detail
{
#ifndef _WIN32
	inline void write_literal(const char* s)
	{
		if (s)
			(void)!write(STDERR_FILENO, s, strlen(s));
	}

	inline void fatal_signal_handler(int signum, siginfo_t* /*si*/, void* /*ctx*/)
	{
		static volatile sig_atomic_t s_in_fatal = 0;
		if (__sync_lock_test_and_set(&s_in_fatal, 1))
			_exit(128 + signum); // 第二次进入立即退出, 防 handler 内再 fault 死循环

		switch (signum)
		{
		case SIGSEGV: write_literal("\n[FATAL] SIGSEGV segmentation fault, terminating with core\n"); break;
		case SIGILL:  write_literal("\n[FATAL] SIGILL illegal instruction, terminating with core\n"); break;
		case SIGFPE:  write_literal("\n[FATAL] SIGFPE floating point exception, terminating with core\n"); break;
		case SIGBUS:  write_literal("\n[FATAL] SIGBUS bus error, terminating with core\n"); break;
		case SIGABRT: write_literal("\n[FATAL] SIGABRT, terminating with core\n"); break;
		default:      write_literal("\n[FATAL] fatal signal, terminating with core\n"); break;
		}
		void* frames[64];
		int n = ::backtrace(frames, 64);
		if (n > 0)
			backtrace_symbols_fd(frames, n, STDERR_FILENO);

		// SA_RESETHAND 已在入口把处置复位为 SIG_DFL, 这里再显式确保一次; 必须显式解除 signum 屏蔽再投递,
		// 否则信号仍处于阻塞/pending 状态, 随后的 _exit 会直接普通退出不产生 core、非 WIFSIGNALED
		signal(signum, SIG_DFL);
		sigset_t unblockSet;
		sigemptyset(&unblockSet);
		sigaddset(&unblockSet, signum);
		(void)sigprocmask(SIG_UNBLOCK, &unblockSet, nullptr);
		(void)kill(getpid(), signum);
		_exit(128 + signum); // 兜底绝不返回 fault PC
	}
#endif

	inline void graceful_signal_handler(int signum)
	{
		// 优雅停机信号: 沿用原契约通知退出回调 (Runner 内仅置 _to_exit 原子/bool 标志)
		if (g_exitHandler)
		{
			g_exitHandler(signum);
			return;
		}
		// 未设置优雅退出回调时: 不在信号上下文调非 async-signal-safe 的 exit(), 也不 _exit(0) 伪装成功;
		// 恢复默认处置并解除阻塞重抛, 保持操作系统标准信号终止语义 (WIFSIGNALED 为真, 退出码不再恒 0)
		signal(signum, SIG_DFL);
		sigset_t unblockSet;
		sigemptyset(&unblockSet);
		sigaddset(&unblockSet, signum);
		(void)sigprocmask(SIG_UNBLOCK, &unblockSet, nullptr);
		(void)kill(getpid(), signum);
		_exit(128 + signum);
	}
}

inline void handle_signal(int signum)
{
	// 兼容旧签名入口 (仅非致命优雅路径使用)
	wt_signal_detail::graceful_signal_handler(signum);
}

inline void install_signal_hooks(TracerLogCallback cbLog, ExitHandler sigHandler = NULL)
{
	g_cbSignalLog = cbLog;
	g_exitHandler = sigHandler;

#ifdef _WIN32
	signal(SIGINT, handle_signal);
	signal(SIGTERM, handle_signal);
	signal(SIGABRT, [](int s) { print_stack_trace(g_cbSignalLog ? g_cbSignalLog : [](const char*){}); _exit(128 + s); });
	signal(SIGSEGV, [](int s) { _exit(128 + s); }); // Windows 致命异常同样绝不返回 fault 指令
	return;
#else
	// 预热 libgcc unwinder (避免首次崩溃时在致命 handler 内懒 dlopen)
	{ void* warm[8]; (void)::backtrace(warm, 8); }

	// 显式忽略 SIGPIPE, 防网络/MQ 写已断开连接时终止进程
	signal(SIGPIPE, SIG_IGN);
	// 保持基线对 SIGHUP 忽略不杀的运维契约 (基线仅记录日志不退出; 日志非信号安全故改为 SIG_IGN)
	signal(SIGHUP, SIG_IGN);

	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = [](int s) { wt_signal_detail::graceful_signal_handler(s); };
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = SA_RESTART;
	sigaction(SIGINT, &sa, nullptr);
	sigaction(SIGTERM, &sa, nullptr);
	sigaction(SIGUSR1, &sa, nullptr);
	sigaction(SIGUSR2, &sa, nullptr);

	struct sigaction fa;
	memset(&fa, 0, sizeof(fa));
	fa.sa_sigaction = wt_signal_detail::fatal_signal_handler;
	sigemptyset(&fa.sa_mask);
	fa.sa_flags = SA_SIGINFO | SA_NODEFER | SA_RESETHAND; // SA_NODEFER+SA_RESETHAND 确保 handler 内重投 signum 立即触发默认 core 动作
	sigaction(SIGSEGV, &fa, nullptr);
	sigaction(SIGILL, &fa, nullptr);
	sigaction(SIGFPE, &fa, nullptr);
	sigaction(SIGBUS, &fa, nullptr);
	sigaction(SIGABRT, &fa, nullptr);
	sigaction(SIGSYS, &fa, nullptr);
	sigaction(SIGTRAP, &fa, nullptr);
	// 不再盲挂 SIGCHLD/SIGURG/SIGIO/SIGALRM/SIGPROF/SIGPIPE 等其它信号, 保留 OS 默认语义
#endif
}
