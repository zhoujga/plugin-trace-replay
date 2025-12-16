#include "../plugin-trace-replay.h"
#include "pie-plugin.h"
#include "symbol-export.h"
#include <atomic>
#include <fmt/format.h>
#include <mutex>
#include <sqlite3.h>
#include <thread>
#include <zmq.h>
#include <cstring>
#include <spdlog/spdlog.h>
#ifdef ANDROID
#include <spdlog/sinks/android_sink.h>
#elif WIN32
#include <spdlog/sinks/msvc_sink.h>
#elif __OHOS__
#include <spdlog/sinks/oh_sink.h>
#endif

#include <spdlog/sinks/basic_file_sink.h>

//数据库名称
static constexpr auto plugin_position_restore_db_name = "/pietrace.db";

//获取所有表的名称
static constexpr auto plugin_position_restore_get_tables = "select name from sqlite_master where type='table' and name != 'sqlite_sequence'";

const char *plugin_position_restore_read_sql0 = "select id,time,text from '{}'";

static constexpr auto plugin_position_restore_plugin_position_replay = "CN.PIESAT.CROSS.PLUGIN-TRACEREPLAY";
static constexpr auto plugin_position_restore_modname_pie_navigation = "CN.PIESAT.CROSS.NAVIGATION";

static constexpr auto plugin_position_restore_msgbus_ipc_rep_protocol = "ipc://piemsgbusreq.ipc";
static constexpr auto plugin_position_restore_msgbus_ws_rep_protocol = "ws://127.0.0.1:11697";
static constexpr auto plugin_position_restore_msgbus_tcp_rep_protocol = "tcp://127.0.0.1:21697";
static constexpr auto plugin_position_restore_msgbus_ipc_pub_protocol = "ipc://piemsgbuspub.ipc";
static constexpr auto plugin_position_restore_msgbus_ws_pub_protocol = "ws://127.0.0.1:11698";
static constexpr auto plugin_position_restore_msgbus_tcp_pub_protocol = "tcp://127.0.0.1:21698";
static constexpr auto plugin_position_restore_header_route_start = "MOD_CMD,CN.PIESAT.CROSS.NAVIGATION,ROUTESTART,";
static constexpr auto plugin_position_restore_header_guidance_start = "MOD_CMD,CN.PIESAT.CROSS.NAVIGATION,GUIDESTART,";
static constexpr auto plugin_position_restore_header_guidance_stop = "MOD_CMD,CN.PIESAT.CROSS.NAVIGATION,GUIDESTOP,";
static constexpr auto plugin_position_restore_cmd_header = "MOD_CMD,CN.PIESAT.CROSS.PLUGIN-TRACEREPLAY,";
static constexpr auto plugin_position_restore_opendb_error = "OPEN DB FAILED!";

static void spdlog_init(const char *path = nullptr) {
#ifdef NDEBUG
    //spdlog::set_level(spdlog::level::off);
#endif
#ifdef ANDROID
    spdlog::default_logger()->sinks().push_back(std::make_shared<spdlog::sinks::android_sink_mt>());
#elif WIN32
    spdlog::default_logger()->sinks().push_back(std::make_shared<spdlog::sinks::msvc_sink_mt>());
#elif __OHOS__
    spdlog::default_logger()->sinks().push_back(std::make_shared<spdlog::sinks::oh_sink_mt>());
#endif
    if (path != nullptr) {
        std::unique_ptr<char[]> path_ptr(new char[1024]);
        char *filepath = path_ptr.get();
        snprintf(filepath, 1024, "%s/plugin-tracereplay.log", path);
        spdlog::default_logger()->sinks().push_back(std::make_shared<spdlog::sinks::basic_file_sink_mt>(filepath));
    }
    spdlog::default_logger()->set_pattern("[thread %t]%+");
    spdlog::default_logger()->flush_on(spdlog::level::info);
}

static void spdlog_deinit() {
    spdlog::default_logger()->sinks().clear();
}


struct _handle_plugin_position_restore {
    std::string m_table_name;
    char *m_db_path{nullptr};
    sqlite3 *m_db{nullptr};
    std::mutex m_mutex;
    std::thread *m_sub_thread{nullptr};
    std::atomic_bool m_sub_thread_exit{false};
    std::atomic_bool m_start_restore{false};
    std::atomic_bool m_start_broadcast_rmc{false};
    std::thread *m_rep_thread{nullptr};
    std::atomic_bool m_rep_thread_exit{false};
    ~_handle_plugin_position_restore();
};

_handle_plugin_position_restore::~_handle_plugin_position_restore() {
    if (m_db_path != nullptr) {
        free(m_db_path);
        m_db_path = nullptr;
    }
    if (m_db != nullptr) {
        sqlite3_close(m_db);
        m_db = nullptr;
    }
    m_start_restore.store(false);
    m_start_broadcast_rmc.store(false);
    m_sub_thread_exit.store(true);
    if (m_sub_thread != nullptr) {
        m_sub_thread->join();
        delete m_sub_thread;
    }
    m_rep_thread_exit.store(true);
    if (m_rep_thread != nullptr) {
        m_rep_thread->join();
        delete m_rep_thread;
    }
}

int plugin_position_restore_sqlite3_open(const char *db_path, sqlite3 *&p_DB) {
    if (p_DB != nullptr) {
        return -1;
    }
    int res = sqlite3_open_v2(db_path, &p_DB, SQLITE_OPEN_READONLY, nullptr);
    if (SQLITE_OK != res) {
        if (p_DB != nullptr) {
            sqlite3_close(p_DB);
            p_DB = nullptr;
        }
    }
    return res;
}

_handle_plugin_position_restore *plugin_position_restore_create(const char *db_root_path) {
    _handle_plugin_position_restore *handle = nullptr;
    if (db_root_path != nullptr) {
        handle = new _handle_plugin_position_restore();
        //创建数据库
        auto db_path = fmt::format("{}{}", db_root_path, plugin_position_restore_db_name);
        handle->m_db_path = (char *) malloc(db_path.length() + 1);
        memcpy(handle->m_db_path, db_path.c_str(), db_path.length() + 1);
    }
    return handle;
}

std::string plugin_position_restore_get_first_table_name(sqlite3 *db) {
    std::string table_name;
    if (db != nullptr) {
        sqlite3_stmt *stmt;
        int rc = sqlite3_prepare_v2(db, plugin_position_restore_get_tables, -1, &stmt, nullptr);
        if (rc == SQLITE_OK) {
            while ((sqlite3_step(stmt)) == SQLITE_ROW) {
                table_name = (char *) sqlite3_column_text(stmt, 0);
                break;
            }
        }
        sqlite3_finalize(stmt);
    }
    return table_name;
}

void plugin_position_restore_listen(_handle_plugin_position_restore *handle) {
    handle->m_sub_thread = new std::thread([handle] {
        SPDLOG_INFO("m_sub_thread is start");
        void *context = zmq_ctx_new();
        void *socket = zmq_socket(context, ZMQ_SUB);
        int flag = 0;
        int ret = zmq_connect(socket, plugin_position_restore_msgbus_tcp_pub_protocol);
        if (ret != 0) {
            flag = 1;
            ret = zmq_connect(socket, plugin_position_restore_msgbus_ipc_pub_protocol);
        }
        if (ret != 0) {
            flag = 2;
            ret = zmq_connect(socket, plugin_position_restore_msgbus_ws_pub_protocol);
        }
        //设置接收超时
        int time_out = 100;
        zmq_setsockopt(socket, ZMQ_RCVTIMEO, &time_out, sizeof(time_out));
        //设置订阅主题
        ret = zmq_setsockopt(socket, ZMQ_SUBSCRIBE, plugin_position_restore_header_guidance_start, strlen(plugin_position_restore_header_guidance_start));
        ret = zmq_setsockopt(socket, ZMQ_SUBSCRIBE, plugin_position_restore_header_guidance_stop, strlen(plugin_position_restore_header_guidance_stop));
        int linger = 0;
        zmq_setsockopt(socket, ZMQ_LINGER, &linger, sizeof(linger));
        while (!handle->m_sub_thread_exit.load()) {
            std::string full_msg;
            int size = 0;
            while (true) {
                //接收消息
                zmq_msg_t sub_msg;
                zmq_msg_init(&sub_msg);
                int msg_size = -1;
                msg_size = zmq_msg_recv(&sub_msg, socket, 0);
                if (msg_size == -1) {
                    zmq_msg_close(&sub_msg);
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    break;
                }
                std::unique_ptr<char[]> msg_char = std::unique_ptr<char[]>(new char[msg_size + 1]{0});
                memcpy(msg_char.get(), zmq_msg_data(&sub_msg), msg_size);
                full_msg += std::string(msg_char.get());
                int more;
                size_t more_size = sizeof(more);
                zmq_getsockopt(socket, ZMQ_RCVMORE, &more, &more_size);
                size += msg_size;
                zmq_msg_close(&sub_msg);
                if (!more)
                    break;
            }
            if (size > 0) {
                std::lock_guard<std::mutex> lock_guard(handle->m_mutex);
                if (strncmp(full_msg.c_str(), plugin_position_restore_header_guidance_start, strlen(plugin_position_restore_header_guidance_start)) == 0) {
                    handle->m_start_broadcast_rmc.store(true);
                } else {
                    handle->m_start_restore.store(false);
                    handle->m_start_broadcast_rmc.store(false);
                }
            }
        }
        if (flag == 0) {
            zmq_disconnect(socket, plugin_position_restore_msgbus_tcp_pub_protocol);
        } else if (flag == 1) {
            zmq_disconnect(socket, plugin_position_restore_msgbus_ipc_pub_protocol);
        } else {
            zmq_disconnect(socket, plugin_position_restore_msgbus_ws_pub_protocol);
        }
        zmq_close(socket);
        zmq_ctx_destroy(context);
    });
}

std::string plugin_position_restore_routing_imp(_handle_plugin_position_restore *handle, const std::string &table_name) {
    std::string result;
    void *context = zmq_ctx_new();
    void *socket = zmq_socket(context, ZMQ_REQ);
    int flag = 0;
    int ret = zmq_connect(socket, plugin_position_restore_msgbus_tcp_rep_protocol);
    if (ret != 0) {
        ret = zmq_connect(socket, plugin_position_restore_msgbus_ipc_rep_protocol);
        flag = 1;
    }
    if (ret != 0) {
        ret = zmq_connect(socket, plugin_position_restore_msgbus_ws_rep_protocol);
        flag = 2;
    }
    //设置接收超时
    int time_out = 3000;
    zmq_setsockopt(socket, ZMQ_RCVTIMEO, &time_out, sizeof(time_out));
    //需要设置ZMQ_LINGER，不然zmq_ctx_destroy会阻塞
    int linger = 0;
    zmq_setsockopt(socket, ZMQ_LINGER, &linger, sizeof(linger));
    std::string sql_read0 = fmt::format(plugin_position_restore_read_sql0, table_name.c_str());
    std::lock_guard<std::mutex> lock_guard(handle->m_mutex);
    sqlite3_stmt *stmt;
    int rec = sqlite3_prepare_v2(handle->m_db, sql_read0.c_str(), -1, &stmt, nullptr);
    if (rec == SQLITE_OK) {
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            //获取每行记录的列数据
            int id = sqlite3_column_int(stmt, 0);
            std::string time = (char *) sqlite3_column_text(stmt, 1);
            std::string msg = (char *) sqlite3_column_text(stmt, 2);

            //将规划指令的'CN.PIESAT.CROSS.NAVIGATION'替换成'CN.PIESAT.CROSS.PLUGIN-TRACEREPLAY'
            size_t pos = msg.find(plugin_position_restore_modname_pie_navigation);
            if (pos != std::string::npos) {
                msg.replace(pos, strlen(plugin_position_restore_modname_pie_navigation), plugin_position_restore_plugin_position_replay);
            }
            SPDLOG_INFO("routing_msg:{}", msg.c_str());

            //发送消息
            auto send_size = msg.length();
            zmq_msg_t send_msg;
            zmq_msg_init_size(&send_msg, send_size);
            memcpy(zmq_msg_data(&send_msg), msg.c_str(), send_size);
            int rc = zmq_msg_send(&send_msg, socket, 0);
            SPDLOG_INFO("routing_msg_send:{}", rc);
            zmq_msg_close(&send_msg);
            //响应消息
            zmq_msg_t req_msg;
            zmq_msg_init(&req_msg);
            int count = zmq_msg_recv(&req_msg, socket, 0);
            SPDLOG_INFO("routing_msg_recv:{}", count);
            //结尾加“\0”，需要判断是否超时
            if (count > 0) {
                std::unique_ptr<char[]> rec_buff = std::unique_ptr<char[]>(new char[count + 1]);
                memcpy(rec_buff.get(), zmq_msg_data(&req_msg), count);
                rec_buff[count] = '\0';
                result = std::string(rec_buff.get());
            }
            zmq_msg_close(&req_msg);
            break;
        }
    }
    sqlite3_finalize(stmt);
    if (flag == 0) {
        zmq_disconnect(socket, plugin_position_restore_msgbus_tcp_rep_protocol);
    } else if (flag == 1) {
        zmq_disconnect(socket, plugin_position_restore_msgbus_ipc_rep_protocol);
    } else {
        zmq_disconnect(socket, plugin_position_restore_msgbus_ws_rep_protocol);
    }
    zmq_close(socket);
    zmq_ctx_destroy(context);
    return result;
}

void plugin_position_restore_rmc_imp(_handle_plugin_position_restore *handle, const std::string &table_name) {
    void *context = zmq_ctx_new();
    void *socket = zmq_socket(context, ZMQ_REQ);
    int flag = 0;
    int ret = zmq_connect(socket, plugin_position_restore_msgbus_tcp_rep_protocol);
    if (ret != 0) {
        ret = zmq_connect(socket, plugin_position_restore_msgbus_ipc_rep_protocol);
        flag = 1;
    }
    if (ret != 0) {
        ret = zmq_connect(socket, plugin_position_restore_msgbus_ws_rep_protocol);
        flag = 2;
    }
    //设置接收超时
    int time_out = 1000;
    zmq_setsockopt(socket, ZMQ_RCVTIMEO, &time_out, sizeof(time_out));
    //需要设置ZMQ_LINGER，不然zmq_ctx_destroy会阻塞
    int linger = 0;
    zmq_setsockopt(socket, ZMQ_LINGER, &linger, sizeof(linger));
    std::string sql_read0 = fmt::format(plugin_position_restore_read_sql0, table_name.c_str());
    std::lock_guard<std::mutex> lock_guard(handle->m_mutex);
    sqlite3_stmt *stmt;
    int rec = sqlite3_prepare_v2(handle->m_db, sql_read0.c_str(), -1, &stmt, nullptr);
    if (rec == SQLITE_OK) {
        int col = 0;
        long long pre_time = 0;
        long long next_time = 0;
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            if (handle->m_rep_thread_exit.load() || !handle->m_start_broadcast_rmc.load()) break;
            if (col != 0) {//剔除第一行
                //获取每行记录的列数据
                int id = sqlite3_column_int(stmt, 0);
                std::string time = (char *) sqlite3_column_text(stmt, 1);
                std::string msg = (char *) sqlite3_column_text(stmt, 2);
                //按照时间间隔发送消息到zmq
                if (col == 1) {
                    pre_time = std::stoll(time);
                    next_time = pre_time;
                } else {
                    next_time = std::stoll(time);
                }
                long long time_interval = next_time - pre_time;//间隔时间为毫秒

                if (col != 1) {
                    if (handle->m_rep_thread_exit.load() || !handle->m_start_broadcast_rmc.load()) {
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(time_interval));
                }
                //发送消息
                auto send_size = msg.length();
                zmq_msg_t send_msg;
                zmq_msg_init_size(&send_msg, send_size);
                memcpy(zmq_msg_data(&send_msg), msg.c_str(), send_size);
                int rc = zmq_msg_send(&send_msg, socket, 0);
                SPDLOG_INFO("rmc_send:{},{}", rc, msg.c_str());
                zmq_msg_close(&send_msg);
                //响应消息
                char rec_buff[1024] = {0};
                int count = -1;
                count = zmq_recv(socket, rec_buff, sizeof(rec_buff), 0);
                SPDLOG_INFO("rmc_recv:{}", count);
                //结尾加“\0”，需要判断是否超时
                if (count > 0) {
                    rec_buff[count] = '\0';
                }
                pre_time = next_time;
                ++col;
            } else {
                ++col;
            }
        }
    }
    sqlite3_finalize(stmt);
    if (flag == 0) {
        zmq_disconnect(socket, plugin_position_restore_msgbus_tcp_rep_protocol);
    } else if (flag == 1) {
        zmq_disconnect(socket, plugin_position_restore_msgbus_ipc_rep_protocol);
    } else {
        zmq_disconnect(socket, plugin_position_restore_msgbus_ws_rep_protocol);
    }
    zmq_close(socket);
    zmq_ctx_destroy(context);
}

std::string plugin_position_restore(_handle_plugin_position_restore *handle) {
    if (handle->m_rep_thread != nullptr) {
        handle->m_rep_thread_exit.store(true);
        handle->m_rep_thread->join();
        delete handle->m_rep_thread;
        handle->m_rep_thread = nullptr;
    }
    handle->m_rep_thread_exit.store(false);
    std::string result_string;
    int status = plugin_position_restore_sqlite3_open(handle->m_db_path, handle->m_db);
    if (status != 0) {//打开数据库失败
        result_string = plugin_position_restore_opendb_error;
    }
    else {
        handle->m_table_name = plugin_position_restore_get_first_table_name(handle->m_db);
        SPDLOG_INFO("table_name:{}", handle->m_table_name.c_str());
        handle->m_start_restore.store(true);
        handle->m_start_broadcast_rmc.store(false);
        result_string = plugin_position_restore_routing_imp(handle, handle->m_table_name);
        handle->m_rep_thread = new std::thread([handle] {
            while (!handle->m_rep_thread_exit.load()) {
                if (handle->m_start_broadcast_rmc.load()) {
                    plugin_position_restore_rmc_imp(handle, handle->m_table_name);
                    break;
                } else {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
            }
            handle->m_start_restore.store(false);
            handle->m_start_broadcast_rmc.store(false);
        });
    }
    return result_string;
}

SYMBOL_EXPORT const char *plugin_trace_replay_version() {
#ifndef GIT_VERSION
#define GIT_VERSION no_git_version
#endif
#define VERSION_QUOTE(name) #name
#define VERSION_STR(macro) VERSION_QUOTE(macro)
    return VERSION_STR(GIT_VERSION);
#undef VERSION_QUOTE
#undef VERSION_STR
}

SYMBOL_EXPORT void *pie_plugin_create(const char *plugin_name, const char *data_path) {
    spdlog_init();
    auto *handle = plugin_position_restore_create(data_path);
    if (handle != nullptr) {
        SPDLOG_INFO("replay_handle is not null!");
        plugin_position_restore_listen(handle);//打开监听
        return static_cast<void *>(handle);
    } else {
        return nullptr;
    }
}

void plugin_position_restore_destroy(_handle_plugin_position_restore *handle) {
    if (handle == nullptr) {
        return;
    }
    delete handle;
    spdlog_deinit();
}

SYMBOL_EXPORT void pie_plugin_destroy(void *pie_plugin) {
    plugin_position_restore_destroy(static_cast<_handle_plugin_position_restore *>(pie_plugin));
}

SYMBOL_EXPORT void *pie_plugin_do(void *pie_plugin, const char *command, int *size) {
    *size = 0;
    std::string result_string;
    char *result = nullptr;
    auto handle = static_cast<_handle_plugin_position_restore *>(pie_plugin);
    if (handle == nullptr) {
        result_string = "plugin_position_restore_handle is null";
    } else {
        std::string std_cmd = command;//完整命令
        if (strncmp(std_cmd.c_str(), plugin_position_restore_cmd_header, strlen(plugin_position_restore_cmd_header)) == 0) {
            result_string = plugin_position_restore(handle);
        }
    }
    if (!result_string.empty()) {
        *size = static_cast<int>(result_string.length());
        result = (char *) malloc(result_string.length() + 1);
        memcpy(result, result_string.c_str(), result_string.length() + 1);
    }
    return result;
}
