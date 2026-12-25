// 测试用假 WtMsgQue 动态库: 签名与 src/WtMsgQue/WtMsgQue.h 真实导出完全一致 (含 2 参 create_server(url, confirm))，验证 ABI 对齐与投递
#include <cstdint>
#include <cstring>
#include <map>
#include <mutex>
#include <string>

namespace
{
	std::mutex g_mtx;
	std::map<std::string, int> g_topics;
	int g_total = 0;
	uint32_t g_next_id = 100;
	int g_destroyed = 0;
	int g_last_confirm = -1; // -1=未调用 create_server, 0=收到 confirm=false, 1=收到 confirm=true
}

extern "C"
{
	uint32_t create_server(const char* url, bool confirm)
	{
		(void)url;
		std::lock_guard<std::mutex> lk(g_mtx);
		g_last_confirm = confirm ? 1 : 0;
		return ++g_next_id;
	}

	void destroy_server(uint32_t sid)
	{
		(void)sid;
		std::lock_guard<std::mutex> lk(g_mtx);
		g_destroyed++;
	}

	void publish_message(uint32_t sid, const char* topic, const char* data, uint32_t len)
	{
		(void)sid; (void)data; (void)len;
		std::lock_guard<std::mutex> lk(g_mtx);
		g_topics[topic ? topic : ""]++;
		g_total++;
	}

	void regiter_callbacks(void (*cb)(uint32_t, const char*, bool))
	{
		(void)cb;
	}

	int fake_mq_topic_count(const char* topic)
	{
		std::lock_guard<std::mutex> lk(g_mtx);
		auto it = g_topics.find(topic ? topic : "");
		return it == g_topics.end() ? 0 : it->second;
	}

	int fake_mq_total()
	{
		std::lock_guard<std::mutex> lk(g_mtx);
		return g_total;
	}

	int fake_mq_last_confirm()
	{
		std::lock_guard<std::mutex> lk(g_mtx);
		return g_last_confirm;
	}

	int fake_mq_destroyed()
	{
		std::lock_guard<std::mutex> lk(g_mtx);
		return g_destroyed;
	}
}
