/*
 * MCP Server Implementation
 * Reference: https://modelcontextprotocol.io/specification/2024-11-05
 */

#include "mcp_server.h"
#include <esp_log.h>
#include <esp_app_desc.h>
#include <esp_timer.h>
#include <algorithm>
#include <cstring>
#include <esp_pthread.h>
#include <ctime>
#include <cstdio>

#include "application.h"
#include "assets/lang_config.h"
#include "display.h"
#include "board.h"

#define TAG "MCP"

#define DEFAULT_TOOLCALL_STACK_SIZE 6144

McpServer::McpServer() {
}

McpServer::~McpServer() {
    for (auto tool : tools_) {
        delete tool;
    }
    tools_.clear();
}

void McpServer::AddCommonTools() {
    // To speed up the response time, we add the common tools to the beginning of
    // the tools list to utilize the prompt cache.
    // Backup the original tools list and restore it after adding the common tools.
    auto original_tools = std::move(tools_);
    auto& board = Board::GetInstance();

    AddTool("self.get_device_status",
        "Provides the real-time information of the device, including the current status of the audio speaker, screen, battery, network, etc.\n"
        "Use this tool for: \n"
        "1. Answering questions about current condition (e.g. what is the current volume of the audio speaker?)\n"
        "2. As the first step to control the device (e.g. turn up / down the volume of the audio speaker, etc.)",
        PropertyList(),
        [&board](const PropertyList& properties) -> ReturnValue {
            return board.GetDeviceStatusJson();
        });

    AddTool("self.audio_speaker.set_volume", 
        "Set the volume of the audio speaker. If the current volume is unknown, you must call `self.get_device_status` tool first and then call this tool.",
        PropertyList({
            Property("volume", kPropertyTypeInteger, 0, 100)
        }), 
        [&board](const PropertyList& properties) -> ReturnValue {
            auto codec = board.GetAudioCodec();
            codec->SetOutputVolume(properties["volume"].value<int>());
            return true;
        });
    
    auto backlight = board.GetBacklight();
    if (backlight) {
        AddTool("self.screen.set_brightness",
            "Set the brightness of the screen.",
            PropertyList({
                Property("brightness", kPropertyTypeInteger, 0, 100)
            }),
            [backlight](const PropertyList& properties) -> ReturnValue {
                uint8_t brightness = static_cast<uint8_t>(properties["brightness"].value<int>());
                backlight->SetBrightness(brightness, true);
                return true;
            });
    }

    auto display = board.GetDisplay();
    if (display && !display->GetTheme().empty()) {
        AddTool("self.screen.set_theme",
            "Set the theme of the screen. The theme can be `light` or `dark`.",
            PropertyList({
                Property("theme", kPropertyTypeString)
            }),
            [display](const PropertyList& properties) -> ReturnValue {
                display->SetTheme(properties["theme"].value<std::string>().c_str());
                return true;
            });
    }

    auto camera = board.GetCamera();
    if (camera) {
        AddTool("self.camera.take_photo",
            "Take a photo and explain it. Use this tool after the user asks you to see something.\n"
            "Args:\n"
            "  `question`: The question that you want to ask about the photo.\n"
            "Return:\n"
            "  A JSON object that provides the photo information.",
            PropertyList({
                Property("question", kPropertyTypeString)
            }),
            [camera](const PropertyList& properties) -> ReturnValue {
                if (!camera->Capture()) {
                    return "{\"success\": false, \"message\": \"Failed to capture photo\"}";
                }
                auto question = properties["question"].value<std::string>();
                return camera->Explain(question);
            });
    }

    // Add reminder tool
    AddTool("self.reminder.set_reminder",
        "Set a reminder with flexible time specification and auto wake-up functionality.\n"
        "Args:\n"
        "  `content`: The reminder content/message.\n"
        "  `time_spec`: Time specification in one of these formats:\n"
        "    - 'X minutes' or 'X分钟' (e.g., '30 minutes', '30分钟')\n"
        "    - 'X hours' or 'X小时' (e.g., '2 hours', '2小时')\n"
        "    - 'HH:MM' for specific time today (e.g., '14:30')\n"
        "    - 'YYYY-MM-DD HH:MM' for specific date and time (e.g., '2024-12-25 09:00')\n"
        "    - If not specified, defaults to 10 minutes from now\n"
        "  `repeat`: Whether the reminder should repeat (default: false).\n"
        "Return:\n"
        "  A JSON object indicating success or failure.",
        PropertyList({
            Property("content", kPropertyTypeString),
            Property("time_spec", kPropertyTypeString, "10 minutes"),
            Property("repeat", kPropertyTypeBoolean, false)
        }),
        [](const PropertyList& properties) -> ReturnValue {
            std::string content = properties["content"].value<std::string>();
            std::string time_spec = properties["time_spec"].value<std::string>();
            bool repeat = properties["repeat"].value<bool>();
            
            // Parse time specification
            uint64_t delay_us = 0;
            std::string parsed_time_info;
            
            // Helper function to parse time specification
            auto parse_time_spec = [&](const std::string& spec) -> bool {
                // Remove leading/trailing whitespace
                std::string trimmed = spec;
                trimmed.erase(0, trimmed.find_first_not_of(" \t"));
                trimmed.erase(trimmed.find_last_not_of(" \t") + 1);
                
                // Check for minutes format
                if (trimmed.find("minutes") != std::string::npos || trimmed.find("分钟") != std::string::npos) {
                    int minutes = 0;
                    if (sscanf(trimmed.c_str(), "%d", &minutes) == 1 && minutes > 0 && minutes <= 1440) {
                        delay_us = static_cast<uint64_t>(minutes) * 60 * 1000000;
                        parsed_time_info = std::to_string(minutes) + " minutes from now";
                        return true;
                    }
                }
                
                // Check for hours format
                if (trimmed.find("hours") != std::string::npos || trimmed.find("小时") != std::string::npos) {
                    int hours = 0;
                    if (sscanf(trimmed.c_str(), "%d", &hours) == 1 && hours > 0 && hours <= 24) {
                        delay_us = static_cast<uint64_t>(hours) * 60 * 60 * 1000000;
                        parsed_time_info = std::to_string(hours) + " hours from now";
                        return true;
                    }
                }
                
                // Check for HH:MM format (today)
                int hour, minute;
                if (sscanf(trimmed.c_str(), "%d:%d", &hour, &minute) == 2 && 
                    hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59) {
                    
                    time_t now = time(NULL);
                    struct tm* tm_now = localtime(&now);
                    
                    // Check if system time is set
                    if (tm_now->tm_year < 2025 - 1900) {
                        ESP_LOGW(TAG, "System time not set, cannot use absolute time");
                        return false;
                    }
                    
                    struct tm target_tm = *tm_now;
                    target_tm.tm_hour = hour;
                    target_tm.tm_min = minute;
                    target_tm.tm_sec = 0;
                    
                    time_t target_time = mktime(&target_tm);
                    
                    // If the time has already passed today, set for tomorrow
                    if (target_time <= now) {
                        target_tm.tm_mday += 1;
                        target_time = mktime(&target_tm);
                    }
                    
                    int64_t diff_seconds = target_time - now;
                    if (diff_seconds > 0) {
                        delay_us = static_cast<uint64_t>(diff_seconds) * 1000000;
                        char time_str[32];
                        strftime(time_str, sizeof(time_str), "%Y-%m-%d %H:%M", &target_tm);
                        parsed_time_info = std::string("at ") + time_str;
                        return true;
                    }
                }
                
                // Check for YYYY-MM-DD HH:MM format
                int year, month, day;
                if (sscanf(trimmed.c_str(), "%d-%d-%d %d:%d", &year, &month, &day, &hour, &minute) == 5 &&
                    year >= 2024 && year <= 2030 && month >= 1 && month <= 12 && 
                    day >= 1 && day <= 31 && hour >= 0 && hour <= 23 && minute >= 0 && minute <= 59) {
                    
                    time_t now = time(NULL);
                    struct tm* tm_now = localtime(&now);
                    
                    // Check if system time is set
                    if (tm_now->tm_year < 2025 - 1900) {
                        ESP_LOGW(TAG, "System time not set, cannot use absolute time");
                        return false;
                    }
                    
                    struct tm target_tm = {};
                    target_tm.tm_year = year - 1900;
                    target_tm.tm_mon = month - 1;
                    target_tm.tm_mday = day;
                    target_tm.tm_hour = hour;
                    target_tm.tm_min = minute;
                    target_tm.tm_sec = 0;
                    target_tm.tm_isdst = -1;
                    
                    time_t target_time = mktime(&target_tm);
                    
                    if (target_time > now) {
                        int64_t diff_seconds = target_time - now;
                        delay_us = static_cast<uint64_t>(diff_seconds) * 1000000;
                        parsed_time_info = trimmed;
                        return true;
                    }
                }
                
                return false;
            };
            
            if (!parse_time_spec(time_spec)) {
                ESP_LOGE(TAG, "Invalid time specification: %s", time_spec.c_str());
                return "{\"success\": false, \"message\": \"Invalid time specification. Use formats like '30 minutes', '2 hours', '14:30', or '2024-12-25 09:00'\"}";
            }
            
            // Log the reminder setting
            ESP_LOGI(TAG, "Setting reminder: '%s' %s, repeat: %s", 
                     content.c_str(), parsed_time_info.c_str(), repeat ? "true" : "false");
            
            // Create reminder data structure
            struct ReminderData {
                std::string content;
                bool repeat;
                uint64_t repeat_interval_us;
                esp_timer_handle_t timer_handle;
            };
            
            // Allocate reminder data (will be freed in timer callback)
            ReminderData* reminder_data = new ReminderData{content, repeat, delay_us, nullptr};
            
            // Create timer configuration
            esp_timer_create_args_t timer_args = {
                .callback = [](void* arg) {
                    ReminderData* data = static_cast<ReminderData*>(arg);
                    
                    // Log reminder trigger
                    ESP_LOGI(TAG, "=== REMINDER TRIGGERED ===");
                    ESP_LOGI(TAG, "Reminder content: %s", data->content.c_str());
                    
                    ESP_LOGI(TAG, "Step 1: Playing reminder sound...");
                    Application::GetInstance().PlaySound(Lang::Sounds::P3_POPUP);
                    
                    // Show alert on display
                    ESP_LOGI(TAG, "Step 2: Showing alert on display...");
                    Application::GetInstance().Alert("提醒", data->content.c_str());
                    
                    // 使用Schedule将语音合成请求移到主任务中执行，避免内存分配错误
                    // 复制内容到局部变量，避免在Schedule回调中访问可能已释放的内存
                    std::string content_copy = data->content;
                    ESP_LOGI(TAG, "Step 3: Scheduling reminder content transmission...");
                    Application::GetInstance().Schedule([content_copy]() {
                        auto& app = Application::GetInstance();
                        auto initial_state = app.GetDeviceState();
                        
                        ESP_LOGI(TAG, "Step 4: Current device state: %d", initial_state);
                        
                        ESP_LOGI(TAG, "Step 5: Playing reminder sound...");
                        app.PlaySound(Lang::Sounds::P3_POPUP);
                        
                        ESP_LOGI(TAG, "Step 6: Displaying reminder content...");
                        auto& board = Board::GetInstance();
                        auto display = board.GetDisplay();
                        if (display) {
                            display->ShowNotification(content_copy);
                        }
                        
                        ESP_LOGI(TAG, "Step 7: Checking device state and establishing connection...");
                        
                        // 检查设备当前状态
                        auto current_state = app.GetDeviceState();
                        ESP_LOGI(TAG, "Current device state: %d", current_state);
                        
                        if (current_state == kDeviceStateIdle) {
                            ESP_LOGI(TAG, "Device is idle, using WakeWordInvoke to wake up...");
                            
                            // 使用WakeWordInvoke唤醒设备
                            std::string wake_word = "你好小智";
                            app.WakeWordInvoke(wake_word);
                            
                            // 等待设备唤醒后发送提醒内容
                            app.Schedule([&app, content_copy]() {
                                vTaskDelay(pdMS_TO_TICKS(4000)); // 等待2秒确保设备唤醒
                                
                                auto protocol = app.GetProtocol();
                                if (protocol) {
                                    std::string reminder_content = "提醒时间到了：" + content_copy;
                                    protocol->SendWakeWordDetected(reminder_content);
                                    ESP_LOGI(TAG, "Reminder content sent after wake up");
                                } else {
                                    ESP_LOGE(TAG, "Protocol not available for wake word");
                                }
                            });
                        } else if (current_state == kDeviceStateListening) {
                            ESP_LOGI(TAG, "Device already listening, sending reminder directly...");
                            
                            // 设备已在监听状态，直接发送提醒内容
                            app.Schedule([&app, content_copy]() {
                                auto protocol = app.GetProtocol();
                                if (protocol) {
                                    std::string reminder_content = "立即提醒我：" + content_copy;
                                    protocol->SendWakeWordDetected(reminder_content);
                                    ESP_LOGI(TAG, "Reminder content sent successfully");
                                } else {
                                    ESP_LOGE(TAG, "Protocol not available");
                                }
                            });
                        } else {
                            ESP_LOGW(TAG, "Device in state %d, using WakeWordInvoke to wake up...", current_state);
                            
                            // 设备在其他状态，使用WakeWordInvoke唤醒
                            std::string wake_word = "你好小智";
                            app.WakeWordInvoke(wake_word);
                            
                            // 延时后发送提醒内容
                            app.Schedule([&app, content_copy]() {
                                vTaskDelay(pdMS_TO_TICKS(4000)); // 等待3秒确保设备唤醒
                                
                                auto protocol = app.GetProtocol();
                                if (protocol) {
                                    std::string reminder_content = "立即提醒我：" + content_copy;
                                    protocol->SendWakeWordDetected(reminder_content);
                                    ESP_LOGI(TAG, "Reminder content sent after wake up");
                                } else {
                                    ESP_LOGE(TAG, "Protocol not available after wake up");
                                }
                            });
                        }
                        
                        ESP_LOGI(TAG, "Step 8: Reminder wake up process initiated successfully");
                    });
                    
                    ESP_LOGI(TAG, "=== REMINDER SETUP COMPLETE ===");
                    
                    // If not repeating, clean up
                    if (!data->repeat) {
                        esp_timer_delete(data->timer_handle);
                        delete data;
                    }
                },
                .arg = reminder_data,
                .dispatch_method = ESP_TIMER_TASK,
                .name = "reminder_timer",
                .skip_unhandled_events = false
            };
            
            // Create and start timer
            esp_err_t err = esp_timer_create(&timer_args, &reminder_data->timer_handle);
            if (err != ESP_OK) {
                delete reminder_data;
                ESP_LOGE(TAG, "Failed to create reminder timer: %s", esp_err_to_name(err));
                return "{\"success\": false, \"message\": \"Failed to create reminder timer\"}";
            }
            
            if (repeat) {
                err = esp_timer_start_periodic(reminder_data->timer_handle, delay_us);
            } else {
                err = esp_timer_start_once(reminder_data->timer_handle, delay_us);
            }
            
            if (err != ESP_OK) {
                esp_timer_delete(reminder_data->timer_handle);
                delete reminder_data;
                ESP_LOGE(TAG, "Failed to start reminder timer: %s", esp_err_to_name(err));
                return "{\"success\": false, \"message\": \"Failed to start reminder timer\"}";
            }
            
            // Create JSON response
            std::string response = "{\"success\": true, \"message\": \"Reminder set successfully\", ";
            response += "\"content\": \"" + content + "\", ";
            response += "\"time_spec\": \"" + time_spec + "\", ";
            response += "\"parsed_time\": \"" + parsed_time_info + "\", ";
            response += "\"repeat\": " + std::string(repeat ? "true" : "false") + "}";
            
            return response;
        });

    // Restore the original tools list to the end of the tools list
    tools_.insert(tools_.end(), original_tools.begin(), original_tools.end());
}

void McpServer::AddTool(McpTool* tool) {
    // Prevent adding duplicate tools
    if (std::find_if(tools_.begin(), tools_.end(), [tool](const McpTool* t) { return t->name() == tool->name(); }) != tools_.end()) {
        ESP_LOGW(TAG, "Tool %s already added", tool->name().c_str());
        return;
    }

    ESP_LOGI(TAG, "Add tool: %s", tool->name().c_str());
    tools_.push_back(tool);
}

void McpServer::AddTool(const std::string& name, const std::string& description, const PropertyList& properties, std::function<ReturnValue(const PropertyList&)> callback) {
    AddTool(new McpTool(name, description, properties, callback));
}

void McpServer::ParseMessage(const std::string& message) {
    cJSON* json = cJSON_Parse(message.c_str());
    if (json == nullptr) {
        ESP_LOGE(TAG, "Failed to parse MCP message: %s", message.c_str());
        return;
    }
    ParseMessage(json);
    cJSON_Delete(json);
}

void McpServer::ParseCapabilities(const cJSON* capabilities) {
    auto vision = cJSON_GetObjectItem(capabilities, "vision");
    if (cJSON_IsObject(vision)) {
        auto url = cJSON_GetObjectItem(vision, "url");
        auto token = cJSON_GetObjectItem(vision, "token");
        if (cJSON_IsString(url)) {
            auto camera = Board::GetInstance().GetCamera();
            if (camera) {
                std::string url_str = std::string(url->valuestring);
                std::string token_str;
                if (cJSON_IsString(token)) {
                    token_str = std::string(token->valuestring);
                }
                camera->SetExplainUrl(url_str, token_str);
            }
        }
    }
}

void McpServer::ParseMessage(const cJSON* json) {
    // Check JSONRPC version
    auto version = cJSON_GetObjectItem(json, "jsonrpc");
    if (version == nullptr || !cJSON_IsString(version) || strcmp(version->valuestring, "2.0") != 0) {
        ESP_LOGE(TAG, "Invalid JSONRPC version: %s", version ? version->valuestring : "null");
        return;
    }
    
    // Check method
    auto method = cJSON_GetObjectItem(json, "method");
    if (method == nullptr || !cJSON_IsString(method)) {
        ESP_LOGE(TAG, "Missing method");
        return;
    }
    
    auto method_str = std::string(method->valuestring);
    if (method_str.find("notifications") == 0) {
        return;
    }
    
    // Check params
    auto params = cJSON_GetObjectItem(json, "params");
    if (params != nullptr && !cJSON_IsObject(params)) {
        ESP_LOGE(TAG, "Invalid params for method: %s", method_str.c_str());
        return;
    }

    auto id = cJSON_GetObjectItem(json, "id");
    if (id == nullptr || !cJSON_IsNumber(id)) {
        ESP_LOGE(TAG, "Invalid id for method: %s", method_str.c_str());
        return;
    }
    auto id_int = id->valueint;
    
    if (method_str == "initialize") {
        if (cJSON_IsObject(params)) {
            auto capabilities = cJSON_GetObjectItem(params, "capabilities");
            if (cJSON_IsObject(capabilities)) {
                ParseCapabilities(capabilities);
            }
        }
        auto app_desc = esp_app_get_description();
        std::string message = "{\"protocolVersion\":\"2024-11-05\",\"capabilities\":{\"tools\":{}},\"serverInfo\":{\"name\":\"" BOARD_NAME "\",\"version\":\"";
        message += app_desc->version;
        message += "\"}}";
        ReplyResult(id_int, message);
    } else if (method_str == "tools/list") {
        std::string cursor_str = "";
        if (params != nullptr) {
            auto cursor = cJSON_GetObjectItem(params, "cursor");
            if (cJSON_IsString(cursor)) {
                cursor_str = std::string(cursor->valuestring);
            }
        }
        GetToolsList(id_int, cursor_str);
    } else if (method_str == "tools/call") {
        if (!cJSON_IsObject(params)) {
            ESP_LOGE(TAG, "tools/call: Missing params");
            ReplyError(id_int, "Missing params");
            return;
        }
        auto tool_name = cJSON_GetObjectItem(params, "name");
        if (!cJSON_IsString(tool_name)) {
            ESP_LOGE(TAG, "tools/call: Missing name");
            ReplyError(id_int, "Missing name");
            return;
        }
        auto tool_arguments = cJSON_GetObjectItem(params, "arguments");
        if (tool_arguments != nullptr && !cJSON_IsObject(tool_arguments)) {
            ESP_LOGE(TAG, "tools/call: Invalid arguments");
            ReplyError(id_int, "Invalid arguments");
            return;
        }
        auto stack_size = cJSON_GetObjectItem(params, "stackSize");
        if (stack_size != nullptr && !cJSON_IsNumber(stack_size)) {
            ESP_LOGE(TAG, "tools/call: Invalid stackSize");
            ReplyError(id_int, "Invalid stackSize");
            return;
        }
        DoToolCall(id_int, std::string(tool_name->valuestring), tool_arguments, stack_size ? stack_size->valueint : DEFAULT_TOOLCALL_STACK_SIZE);
    } else {
        ESP_LOGE(TAG, "Method not implemented: %s", method_str.c_str());
        ReplyError(id_int, "Method not implemented: " + method_str);
    }
}

void McpServer::ReplyResult(int id, const std::string& result) {
    std::string payload = "{\"jsonrpc\":\"2.0\",\"id\":";
    payload += std::to_string(id) + ",\"result\":";
    payload += result;
    payload += "}";
    Application::GetInstance().SendMcpMessage(payload);
}

void McpServer::ReplyError(int id, const std::string& message) {
    std::string payload = "{\"jsonrpc\":\"2.0\",\"id\":";
    payload += std::to_string(id);
    payload += ",\"error\":{\"message\":\"";
    payload += message;
    payload += "\"}}";
    Application::GetInstance().SendMcpMessage(payload);
}

void McpServer::GetToolsList(int id, const std::string& cursor) {
    const int max_payload_size = 8000;
    std::string json = "{\"tools\":[";
    
    bool found_cursor = cursor.empty();
    auto it = tools_.begin();
    std::string next_cursor = "";
    
    while (it != tools_.end()) {
        // 如果我们还没有找到起始位置，继续搜索
        if (!found_cursor) {
            if ((*it)->name() == cursor) {
                found_cursor = true;
            } else {
                ++it;
                continue;
            }
        }
        
        // 添加tool前检查大小
        std::string tool_json = (*it)->to_json() + ",";
        if (json.length() + tool_json.length() + 30 > max_payload_size) {
            // 如果添加这个tool会超出大小限制，设置next_cursor并退出循环
            next_cursor = (*it)->name();
            break;
        }
        
        json += tool_json;
        ++it;
    }
    
    if (json.back() == ',') {
        json.pop_back();
    }
    
    if (json.back() == '[' && !tools_.empty()) {
        // 如果没有添加任何tool，返回错误
        ESP_LOGE(TAG, "tools/list: Failed to add tool %s because of payload size limit", next_cursor.c_str());
        ReplyError(id, "Failed to add tool " + next_cursor + " because of payload size limit");
        return;
    }

    if (next_cursor.empty()) {
        json += "]}";
    } else {
        json += "],\"nextCursor\":\"" + next_cursor + "\"}";
    }
    
    ReplyResult(id, json);
}

void McpServer::DoToolCall(int id, const std::string& tool_name, const cJSON* tool_arguments, int stack_size) {
    auto tool_iter = std::find_if(tools_.begin(), tools_.end(), 
                                 [&tool_name](const McpTool* tool) { 
                                     return tool->name() == tool_name; 
                                 });
    
    if (tool_iter == tools_.end()) {
        ESP_LOGE(TAG, "tools/call: Unknown tool: %s", tool_name.c_str());
        ReplyError(id, "Unknown tool: " + tool_name);
        return;
    }

    PropertyList arguments = (*tool_iter)->properties();
    try {
        for (auto& argument : arguments) {
            bool found = false;
            if (cJSON_IsObject(tool_arguments)) {
                auto value = cJSON_GetObjectItem(tool_arguments, argument.name().c_str());
                if (argument.type() == kPropertyTypeBoolean && cJSON_IsBool(value)) {
                    argument.set_value<bool>(value->valueint == 1);
                    found = true;
                } else if (argument.type() == kPropertyTypeInteger && cJSON_IsNumber(value)) {
                    argument.set_value<int>(value->valueint);
                    found = true;
                } else if (argument.type() == kPropertyTypeString && cJSON_IsString(value)) {
                    argument.set_value<std::string>(value->valuestring);
                    found = true;
                }
            }

            if (!argument.has_default_value() && !found) {
                ESP_LOGE(TAG, "tools/call: Missing valid argument: %s", argument.name().c_str());
                ReplyError(id, "Missing valid argument: " + argument.name());
                return;
            }
        }
    } catch (const std::exception& e) {
        ESP_LOGE(TAG, "tools/call: %s", e.what());
        ReplyError(id, e.what());
        return;
    }

    // Start a task to receive data with stack size
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.thread_name = "tool_call";
    cfg.stack_size = stack_size;
    cfg.prio = 1;
    esp_pthread_set_cfg(&cfg);

    // Use a thread to call the tool to avoid blocking the main thread
    tool_call_thread_ = std::thread([this, id, tool_iter, arguments = std::move(arguments)]() {
        try {
            ReplyResult(id, (*tool_iter)->Call(arguments));
        } catch (const std::exception& e) {
            ESP_LOGE(TAG, "tools/call: %s", e.what());
            ReplyError(id, e.what());
        }
    });
    tool_call_thread_.detach();
}