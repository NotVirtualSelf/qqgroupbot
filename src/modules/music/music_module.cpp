/**
 * @file music_module.cpp
 * @brief 音乐订阅与新歌监控推送主业务模块实现
 * @details 实现了群命令交互路由、候选防错消歧卡片生成、新专辑/单曲轮询与严格逐个推送、
 *          私聊管理员鉴权与网易云扫码登录流程。
 */

#include "bot/modules/music/music_module.hpp"

#include <iostream>
#include <sstream>
#include <chrono>
#include <cctype>
#include <algorithm>
#include <filesystem>
#include <set>

namespace bot::module::music {

namespace {

std::string trim(const std::string& str) {
    auto first = str.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return "";
    auto last = str.find_last_not_of(" \t\r\n");
    return str.substr(first, (last - first + 1));
}

std::string to_lower(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::vector<bot::protocol::ForwardNode> strip_cq_images(const std::vector<bot::protocol::ForwardNode>& nodes) {
    auto result = nodes;
    for (auto& node : result) {
        std::string& s = node.data.content;
        size_t pos = 0;
        while ((pos = s.find("[CQ:image", pos)) != std::string::npos) {
            size_t end_pos = s.find(']', pos);
            if (end_pos == std::string::npos) {
                break;
            }
            if (pos > 0 && s[pos - 1] == '\n') {
                s.erase(pos - 1, end_pos - (pos - 1) + 1);
                pos = pos - 1;
            } else {
                s.erase(pos, end_pos - pos + 1);
            }
        }
        if (s.empty()) {
            s = "（暂无封面）";
        }
    }
    return result;
}

std::string escape_cq(const std::string& str) {
    std::string res;
    for (char c : str) {
        if (c == '&') res += "&amp;";
        else if (c == '[') res += "&#91;";
        else if (c == ']') res += "&#93;";
        else if (c == ',') res += "&#44;";
        else res += c;
    }
    return res;
}

// 解码下一个 UTF-8 字符，返回 (codepoint, byte_len)
std::pair<uint32_t, size_t> decode_utf8(const std::string& str, size_t index) {
    if (index >= str.size()) return {0, 0};
    unsigned char c = static_cast<unsigned char>(str[index]);
    if (c < 0x80) {
        return {c, 1};
    } else if ((c & 0xE0) == 0xC0) {
        if (index + 1 >= str.size()) return {c, 1};
        uint32_t cp = ((c & 0x1F) << 6) | (static_cast<unsigned char>(str[index + 1]) & 0x3F);
        return {cp, 2};
    } else if ((c & 0xF0) == 0xE0) {
        if (index + 2 >= str.size()) return {c, 1};
        uint32_t cp = ((c & 0x0F) << 12) |
                      ((static_cast<unsigned char>(str[index + 1]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(str[index + 2]) & 0x3F);
        return {cp, 3};
    } else if ((c & 0xF8) == 0xF0) {
        if (index + 3 >= str.size()) return {c, 1};
        uint32_t cp = ((c & 0x07) << 18) |
                      ((static_cast<unsigned char>(str[index + 1]) & 0x3F) << 12) |
                      ((static_cast<unsigned char>(str[index + 2]) & 0x3F) << 6) |
                      (static_cast<unsigned char>(str[index + 3]) & 0x3F);
        return {cp, 4};
    }
    return {c, 1};
}

// 计算单个 Unicode 字符的视觉显示宽度 (半角字符=1, 全角/CJK/Emoji=2)
int get_code_point_width(uint32_t cp) {
    if (cp < 0x80) return 1;
    if ((cp >= 0x1100 && cp <= 0x115F) ||
        (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) ||
        (cp >= 0xAC00 && cp <= 0xD7A3) ||
        (cp >= 0xF900 && cp <= 0xFAFF) ||
        (cp >= 0xFE10 && cp <= 0xFE19) ||
        (cp >= 0xFE30 && cp <= 0xFE6F) ||
        (cp >= 0xFF00 && cp <= 0xFF60) ||
        (cp >= 0xFFE0 && cp <= 0xFFE6) ||
        (cp >= 0x1F000 && cp <= 0x1FFFF) ||
        (cp >= 0x20000 && cp <= 0x3FFFF)) {
        return 2;
    }
    return 1;
}

// 计算 UTF-8 字符串的总视觉显示宽度
int get_str_display_width(const std::string& str) {
    int total = 0;
    size_t i = 0;
    while (i < str.size()) {
        auto [cp, len] = decode_utf8(str, i);
        total += get_code_point_width(cp);
        i += (len > 0 ? len : 1);
    }
    return total;
}

// 格式化艺术家单行内容：例如 ┃[网易云] Porter Robinson
// 当整行显示宽度超过 max_line_width (默认 26，针对手机 QQ 聊天气泡不折行的大众且保守选择) 时截断并追加 ...
std::string format_artist_line(const std::string& plat_tag, const std::string& artist_name, int max_line_width = 26) {
    std::string prefix = "┃[" + plat_tag + "] ";
    int prefix_w = get_str_display_width(prefix);
    int max_name_w = (max_line_width > prefix_w) ? (max_line_width - prefix_w) : 0;

    int name_w = get_str_display_width(artist_name);
    if (name_w <= max_name_w) {
        return prefix + artist_name;
    }

    int target_w = (max_name_w >= 3) ? (max_name_w - 3) : 0;
    std::string truncated_name;
    int curr_w = 0;
    size_t i = 0;
    while (i < artist_name.size()) {
        auto [cp, len] = decode_utf8(artist_name, i);
        int w = get_code_point_width(cp);
        if (curr_w + w > target_w) {
            break;
        }
        truncated_name.append(artist_name, i, len);
        curr_w += w;
        i += (len > 0 ? len : 1);
    }
    return prefix + truncated_name + "...";
}

// 构造关注结果卡片文本
std::string format_follow_response(const std::vector<std::pair<std::string, std::string>>& added,
                                   const std::vector<std::pair<std::string, std::string>>& skipped) {
    std::ostringstream oss;
    if (!added.empty()) {
        oss << "┏⊕ Added━";
        for (const auto& item : added) {
            oss << "\n" << format_artist_line(item.first, item.second);
        }
        if (!skipped.empty()) {
            oss << "\n┣⊗ Skipped━";
            for (const auto& item : skipped) {
                oss << "\n" << format_artist_line(item.first, item.second);
            }
        }
    } else if (!skipped.empty()) {
        oss << "┏⊗ Skipped━";
        for (const auto& item : skipped) {
            oss << "\n" << format_artist_line(item.first, item.second);
        }
    }
    return oss.str();
}

// 构造取关结果卡片文本
std::string format_unfollow_response(const std::vector<std::pair<std::string, std::string>>& removed) {
    std::ostringstream oss;
    oss << "┏⊖ Removed━";
    for (const auto& item : removed) {
        oss << "\n" << format_artist_line(item.first, item.second);
    }
    return oss.str();
}

std::string get_platform_display_tag(const std::string& platform) {
    if (platform == "qqmusic" || platform == "qq") {
        return "QQ音乐";
    }
    return "网易云";
}

std::string get_platform_full_name(const std::string& platform) {
    if (platform == "qqmusic" || platform == "qq") {
        return "QQ音乐";
    }
    return "网易云音乐";
}

// 去除歌单名外层成对的中英文引号 ("..." / “...” / '...')
std::string strip_surrounding_quotes(const std::string& raw) {
    std::string s = trim(raw);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\''))) {
        return trim(s.substr(1, s.size() - 2));
    }
    const std::string cn_open = "\xE2\x80\x9C";  // “
    const std::string cn_close = "\xE2\x80\x9D"; // ”
    if (s.size() >= cn_open.size() + cn_close.size() &&
        s.rfind(cn_open, 0) == 0 &&
        s.compare(s.size() - cn_close.size(), cn_close.size(), cn_close) == 0) {
        return trim(s.substr(cn_open.size(), s.size() - cn_open.size() - cn_close.size()));
    }
    return s;
}

// UTF-8 安全截断歌手名 (供候选歌单前两首曲目预览使用)
std::string truncate_artist_preview(const std::string& str, size_t max_chars = 18) {
    size_t char_count = 0;
    size_t byte_index = 0;
    size_t truncate_byte_pos = 0;
    size_t target_cutoff = (max_chars > 3) ? (max_chars - 2) : max_chars;

    while (byte_index < str.size()) {
        auto [cp, len] = decode_utf8(str, byte_index);
        (void)cp;
        size_t char_len = (len > 0) ? static_cast<size_t>(len) : 1;
        if (byte_index + char_len > str.size()) break;
        byte_index += char_len;
        ++char_count;
        if (char_count == target_cutoff) {
            truncate_byte_pos = byte_index;
        }
    }

    if (char_count > max_chars) {
        if (truncate_byte_pos == 0) truncate_byte_pos = byte_index;
        std::string res = str.substr(0, truncate_byte_pos);
        while (!res.empty() && (res.back() == ' ' || res.back() == '/')) {
            res.pop_back();
        }
        return res + "...";
    }
    return str;
}

// 格式化底部歌单行：例如 ┗歌单：「群友精选」
// 当整行显示宽度超过 max_line_width (默认 26) 时截断歌单名并追加 ...
std::string format_playlist_footer(const std::string& playlist_name, int max_line_width = 26) {
    const std::string prefix = "┗歌单：「";
    const std::string suffix = "」";
    int fixed_w = get_str_display_width(prefix) + get_str_display_width(suffix);
    int max_name_w = (max_line_width > fixed_w) ? (max_line_width - fixed_w) : 0;

    if (get_str_display_width(playlist_name) <= max_name_w) {
        return prefix + playlist_name + suffix;
    }

    int target_w = (max_name_w >= 3) ? (max_name_w - 3) : 0;
    std::string truncated;
    int curr_w = 0;
    size_t i = 0;
    while (i < playlist_name.size()) {
        auto [cp, len] = decode_utf8(playlist_name, i);
        int w = get_code_point_width(cp);
        if (curr_w + w > target_w) {
            break;
        }
        truncated.append(playlist_name, i, len);
        curr_w += w;
        i += (len > 0 ? len : 1);
    }
    return prefix + truncated + "..." + suffix;
}

// 构造 /添加音乐 结果卡片文本
std::string format_add_songs_response(const std::string& playlist_name,
                                      const std::vector<std::pair<std::string, std::string>>& added,
                                      const std::vector<std::pair<std::string, std::string>>& skipped,
                                      const std::vector<std::pair<std::string, std::string>>& failed) {
    std::ostringstream oss;
    bool first_section = true;
    if (!added.empty()) {
        oss << "┏⊕ Added━";
        for (const auto& item : added) {
            oss << "\n" << format_artist_line(item.first, item.second);
        }
        first_section = false;
    }
    if (!skipped.empty()) {
        oss << (first_section ? "┏⊗ Skipped━" : "\n┣⊗ Skipped━");
        for (const auto& item : skipped) {
            oss << "\n" << format_artist_line(item.first, item.second);
        }
        first_section = false;
    }
    if (!failed.empty()) {
        oss << (first_section ? "┏✕ Failed━" : "\n┣✕ Failed━");
        for (const auto& item : failed) {
            oss << "\n" << format_artist_line(item.first, item.second);
        }
    }
    if (!playlist_name.empty()) {
        oss << "\n" << format_playlist_footer(playlist_name);
    }
    return oss.str();
}

// 解析可选音乐平台别名，命中返回规范平台标识，否则返回空串
std::string parse_optional_platform_token(const std::string& token) {
    std::string lower = token;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
    if (lower == "netease" || lower == "wyy" || lower == "163" || token == "网易云" || token == "网易云音乐") {
        return "netease";
    }
    if (lower == "qq" || lower == "qqmusic" || lower == "tx" || lower == "qq音乐" || token == "QQ音乐") {
        return "qqmusic";
    }
    return "";
}

bool parse_time_hh_mm(const std::string& str, int& out_hour, int& out_minute) {
    std::string s = trim(str);
    if (s.empty()) return false;

    // 将中文全角冒号 '：' 替换为半角 ':'
    std::string norm;
    for (size_t i = 0; i < s.size(); ) {
        if (static_cast<unsigned char>(s[i]) == 0xEF && i + 2 < s.size() &&
            static_cast<unsigned char>(s[i+1]) == 0xBC && static_cast<unsigned char>(s[i+2]) == 0x9A) {
            norm += ':';
            i += 3;
        } else {
            norm += s[i];
            i++;
        }
    }

    auto colon_pos = norm.find(':');
    if (colon_pos == std::string::npos) return false;

    std::string h_str = trim(norm.substr(0, colon_pos));
    std::string m_str = trim(norm.substr(colon_pos + 1));
    if (h_str.empty() || m_str.empty()) return false;

    try {
        int h = std::stoi(h_str);
        int m = std::stoi(m_str);
        if (h < 0 || h > 23 || m < 0 || m > 59) {
            return false;
        }
        out_hour = h;
        out_minute = m;
        return true;
    } catch (...) {
        return false;
    }
}

int get_cycle_offset_minutes(int h, int m, int update_h, int update_m) {
    int t = h * 60 + m;
    int update_t = update_h * 60 + update_m;
    if (t >= update_t) {
        return t - update_t;
    } else {
        return (1440 - update_t) + t;
    }
}

std::string format_time_label(int hour, int minute, int update_hour, int update_minute) {
    int t = hour * 60 + minute;
    int update_t = update_hour * 60 + update_minute;
    std::string day_prefix = (t >= update_t) ? "今日" : "次日";
    char buf[16];
    std::snprintf(buf, sizeof(buf), "%02d:%02d", hour, minute);
    return day_prefix + " " + buf;
}

} // namespace

MusicModule::MusicModule(boost::asio::io_context& ioc,
                         bot::protocol::RpcClient& rpc_client,
                         std::string db_path,
                         std::chrono::seconds poll_interval,
                         std::chrono::seconds cover_update_interval)
    : ioc_(ioc)
    , rpc_client_(rpc_client)
    , db_(std::move(db_path))
    , netease_(std::make_shared<NeteaseClient>())
    , poll_interval_(poll_interval)
    , timer_(ioc)
    , cover_update_interval_(cover_update_interval)
    , cover_timer_(ioc)
{
    daily_manager_ = std::make_unique<DailyMusicManager>(ioc_, rpc_client_, db_);
    daily_manager_->register_recommender(std::make_shared<NeteaseDailySongRecommender>(netease_));
    add_known_group(1022206916);
}

bool MusicModule::is_bot_in_group(int64_t group_id) const {
    if (group_id <= 0) return false;
    std::lock_guard<std::mutex> lock(groups_mutex_);
    return known_groups_.find(group_id) != known_groups_.end();
}

void MusicModule::add_known_group(int64_t group_id) {
    if (group_id <= 0) return;
    std::lock_guard<std::mutex> lock(groups_mutex_);
    known_groups_.insert(group_id);
}

MusicModule::~MusicModule() {
    stop();
}

bool MusicModule::start() {
    if (!db_.init()) {
        std::cerr << "[MusicModule] Failed to initialize database" << std::endl;
        return false;
    }

    add_known_group(1022206916);
    for (int64_t gid : db_.get_all_known_groups()) {
        add_known_group(gid);
    }

    std::string saved_cookie = db_.get_config("netease_cookie");
    if (!saved_cookie.empty()) {
        netease_->set_cookie(saved_cookie);
        std::cout << "[MusicModule] Loaded NetEase cookie from database." << std::endl;
    }

    is_running_ = true;
    schedule_timer();
    schedule_cover_timer();
    if (daily_manager_) {
        auto time_cfg = db_.get_daily_music_time_config();
        daily_manager_->update_schedule_times(time_cfg.push_hour, time_cfg.push_minute, time_cfg.eval_hour, time_cfg.eval_minute);
        daily_manager_->start();
    }
    std::cout << "[MusicModule] MusicModule started! Polling interval: "
              << poll_interval_.count() << "s, Daily cover update interval: "
              << cover_update_interval_.count() << "s." << std::endl;
    return true;
}

void MusicModule::stop() {
    if (!is_running_.exchange(false)) {
        return;
    }
    if (daily_manager_) {
        daily_manager_->stop();
    }
    cancel_qr_login_session();
    boost::system::error_code ec;
    timer_.cancel(ec);
    cover_timer_.cancel(ec);
}

bool MusicModule::handle_group_reaction(const bot::protocol::GroupReactionEvent& event) {
    if (event.self_id > 0) {
        rpc_client_.set_self_id(event.self_id);
    }
    add_known_group(event.group_id);
    if (!db_.is_group_allowed(event.group_id)) {
        return false;
    }
    if (daily_manager_) {
        daily_manager_->handle_reaction(event);
        return true;
    }
    return false;
}

void MusicModule::schedule_timer() {
    if (!is_running_) return;

    timer_.expires_after(poll_interval_);
    timer_.async_wait([this](const boost::system::error_code& ec) {
        on_timer(ec);
    });
}

void MusicModule::on_timer(const boost::system::error_code& ec) {
    if (ec || !is_running_) {
        return;
    }

    check_new_albums_once();
    schedule_timer();
}

void MusicModule::schedule_cover_timer() {
    if (!is_running_) return;

    cover_timer_.expires_after(cover_update_interval_);
    cover_timer_.async_wait([this](const boost::system::error_code& ec) {
        on_cover_timer(ec);
    });
}

void MusicModule::on_cover_timer(const boost::system::error_code& ec) {
    if (ec || !is_running_) {
        return;
    }

    update_artist_covers_once(false);
    schedule_cover_timer();
}

void MusicModule::update_artist_covers_once(bool force) {
    auto artists = db_.get_all_unique_artists();
    if (artists.empty()) {
        return;
    }

    int64_t now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()
    ).count();

    std::cout << "[MusicModule] Updating artist covers (daily silent refresh)..." << std::endl;

    for (const auto& artist : artists) {
        // 如果未开启强制更新，且上次更新在 24 小时 (86400 秒) 之内，则跳过
        if (!force && artist.cover_updated_at > 0 && (now - artist.cover_updated_at) < 86400) {
            continue;
        }

        std::string new_pic_url;
        if (artist.platform == "qqmusic" || artist.platform == "qq") {
            new_pic_url = qqmusic_.get_artist_pic_url(artist.artist_id, artist.artist_name, artist.pic_url);
        } else if (artist.platform == "netease" || artist.platform.empty()) {
            new_pic_url = netease_->get_artist_pic_url(artist.artist_id);
        }

        if (!new_pic_url.empty()) {
            db_.update_artist_pic_url(artist.artist_id, new_pic_url, artist.platform, now);
        } else {
            // 保持原封面不变，但刷新检查时间戳
            db_.update_artist_pic_url(artist.artist_id, artist.pic_url, artist.platform, now);
        }
    }
}

std::string MusicModule::format_track_duration(int64_t duration_ms) {
    int64_t sec = duration_ms / 1000;
    int64_t m = sec / 60;
    int64_t s = sec % 60;
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%02lld分%02lld秒", static_cast<long long>(m), static_cast<long long>(s));
    return std::string(buf);
}

std::string MusicModule::format_total_duration(int64_t duration_ms) {
    int64_t total_sec = duration_ms / 1000;
    int64_t h = total_sec / 3600;
    int64_t m = (total_sec % 3600) / 60;
    int64_t s = total_sec % 60;
    char buf[64];
    if (h > 0) {
        std::snprintf(buf, sizeof(buf), "%lld小时%02lld分%02lld秒",
                      static_cast<long long>(h), static_cast<long long>(m), static_cast<long long>(s));
    } else {
        std::snprintf(buf, sizeof(buf), "%02lld分%02lld秒",
                      static_cast<long long>(m), static_cast<long long>(s));
    }
    return std::string(buf);
}

std::string MusicModule::get_bot_uin() const {
    return rpc_client_.self_uin();
}

std::vector<bot::protocol::ForwardNode> MusicModule::build_album_forward_nodes(const AlbumDetail& album, const std::string& bot_uin) {
    std::vector<bot::protocol::ForwardNode> nodes;

    // 只有一首单曲时：判定为新单曲卡片 (顺序：单曲 -> 创作者 -> 基本信息 -> 封面)
    if (album.tracks.size() == 1) {
        const auto& track = album.tracks[0];

        // 1. 单曲：「歌曲名」
        {
            bot::protocol::ForwardNode node;
            node.data.name = "单曲";
            node.data.uin = bot_uin;
            std::string song_name = !track.name.empty() ? track.name : album.name;
            node.data.content = "「" + song_name + "」";
            nodes.push_back(std::move(node));
        }

        // 2. 创作者：「所有艺术家」
        {
            bot::protocol::ForwardNode node;
            node.data.name = "创作者";
            node.data.uin = bot_uin;
            std::string creator = !track.artist_name.empty() ? track.artist_name : album.artist_name;
            node.data.content = "「" + creator + "」";
            nodes.push_back(std::move(node));
        }

        // 3. 基本信息：「单曲时长」
        {
            bot::protocol::ForwardNode node;
            node.data.name = "基本信息";
            node.data.uin = bot_uin;
            node.data.content = "「" + format_track_duration(track.duration_ms) + "」";
            nodes.push_back(std::move(node));
        }

        // 4. 封面：（封面）
        {
            bot::protocol::ForwardNode node;
            node.data.name = "封面";
            node.data.uin = bot_uin;
            node.data.content = !album.pic_url.empty() ? ("[CQ:image,file=" + album.pic_url + "]") : "（暂无封面）";
            nodes.push_back(std::move(node));
        }

        return nodes;
    }

    // 多首曲目时：判定为新专辑卡片 (顺序：专辑 -> 创作者 -> 基本信息 -> 封面 -> 曲目列表)
    // 1. 专辑
    {
        bot::protocol::ForwardNode node;
        node.data.name = "专辑";
        node.data.uin = bot_uin;
        node.data.content = "「" + album.name + "」";
        nodes.push_back(std::move(node));
    }

    // 2. 创作者
    {
        bot::protocol::ForwardNode node;
        node.data.name = "创作者";
        node.data.uin = bot_uin;
        node.data.content = "「" + album.artist_name + "」";
        nodes.push_back(std::move(node));
    }

    // 3. 基本信息
    {
        bot::protocol::ForwardNode node;
        node.data.name = "基本信息";
        node.data.uin = bot_uin;
        node.data.content = "「" + std::to_string(album.tracks.size()) + "首 · " + format_total_duration(album.total_duration_ms) + "」";
        nodes.push_back(std::move(node));
    }

    // 4. 封面
    {
        bot::protocol::ForwardNode node;
        node.data.name = "封面";
        node.data.uin = bot_uin;
        node.data.content = !album.pic_url.empty() ? ("[CQ:image,file=" + album.pic_url + "]") : "（暂无封面）";
        nodes.push_back(std::move(node));
    }

    // 5 ~ N+4. 各曲目：曲目 #1、曲目 #2...
    for (size_t i = 0; i < album.tracks.size(); ++i) {
        const auto& track = album.tracks[i];
        bot::protocol::ForwardNode node;
        node.data.name = "曲目 #" + std::to_string(i + 1);
        node.data.uin = bot_uin;
        std::string creator = !track.artist_name.empty() ? track.artist_name : album.artist_name;
        node.data.content = track.name + "\n- " + creator + "\n- " + format_track_duration(track.duration_ms);
        nodes.push_back(std::move(node));
    }

    return nodes;
}

void MusicModule::check_new_songs_once(int64_t target_group) {
    check_new_albums_once(target_group);
}

void MusicModule::check_new_albums_once(int64_t target_group) {
    std::cout << "[MusicModule] Checking for new albums (target_group=" << target_group << ")..." << std::endl;

    std::vector<ArtistSubscription> artists_to_check;
    if (target_group != 0) {
        auto group_subs = db_.get_group_subscriptions(target_group);
        if (group_subs.empty()) {
            rpc_client_.send_group_msg(target_group, "𝐢 | 未查询到新歌");
            return;
        }
        std::set<std::pair<int64_t, std::string>> seen;
        for (const auto& sub : group_subs) {
            if (seen.insert({sub.artist_id, sub.platform}).second) {
                artists_to_check.push_back(sub);
            }
        }
    } else {
        artists_to_check = db_.get_all_unique_artists();
        if (artists_to_check.empty()) {
            std::cout << "[MusicModule] No artists currently subscribed across all groups." << std::endl;
            return;
        }
    }

    std::vector<AlbumPushItem> push_queue;
    int target_group_found_new = 0;

    for (const auto& artist : artists_to_check) {
        bool is_qq = (artist.platform == "qqmusic" || artist.platform == "qq");
        std::vector<AlbumItem> latest_albums;
        if (is_qq) {
            latest_albums = qqmusic_.get_artist_albums(artist.artist_id, artist.artist_name, artist.pic_url, 5);
        } else {
            latest_albums = netease_->get_artist_albums(artist.artist_id, 5);
        }

        for (const auto& album_item : latest_albums) {
            // 1. 本平台已推送排重校验
            if (db_.is_album_pushed(album_item.id, artist.platform)) {
                continue;
            }

            // 2. 跨平台多源排重校验：针对不同平台的同一张专辑，一天内 (86400秒) 只推送其中一个平台，决定依据为第一个轮询到结果的平台
            if (db_.is_album_recently_pushed_cross_platform(artist.artist_name, album_item.name, 86400, artist.platform)) {
                std::cout << "[MusicModule] Album [" << album_item.name << "] by [" << artist.artist_name
                          << "] was already pushed on another platform within 24h. Skipping broadcast for platform ["
                          << artist.platform << "]." << std::endl;
                // 标记本平台也已处理入库，避免未来跨天重新触发推送
                db_.record_pushed_album(album_item.id, artist.artist_id, album_item.name, album_item.publish_time,
                                        artist.platform, artist.artist_name);
                continue;
            }

            // 发现新专辑发布！并且是首个轮询到结果的平台！
            std::cout << "[MusicModule] New album detected! [" << album_item.name
                      << "] by " << artist.artist_name << " on platform [" << artist.platform
                      << "] (Album ID: " << album_item.id << ")" << std::endl;

            // 立即记录入库避免重复推送
            db_.record_pushed_album(album_item.id, artist.artist_id, album_item.name, album_item.publish_time,
                                    artist.platform, artist.artist_name);

            // 查询专辑完整详情与曲目列表
            std::optional<AlbumDetail> album_opt;
            if (is_qq) {
                album_opt = qqmusic_.get_album_detail(album_item.id);
            } else {
                album_opt = netease_->get_album_detail(album_item.id);
            }

            AlbumDetail detail;
            if (album_opt) {
                detail = std::move(*album_opt);
            } else {
                detail.id = album_item.id;
                detail.name = album_item.name;
                detail.pic_url = album_item.pic_url;
                detail.publish_time = album_item.publish_time;
                detail.artist_name = !album_item.artist_name.empty() ? album_item.artist_name : artist.artist_name;
            }

            if (detail.artist_name.empty()) {
                detail.artist_name = artist.artist_name;
            }

            // 查询所有订阅了该艺术家的群 (跨平台联合去重通知)
            std::vector<int64_t> subscriber_groups;
            if (target_group != 0) {
                subscriber_groups = db_.get_subscribers_for_artist_name(artist.artist_name);
                if (subscriber_groups.empty()) {
                    subscriber_groups = db_.get_subscribers_for_artist(artist.artist_id, artist.platform);
                }
                if (std::find(subscriber_groups.begin(), subscriber_groups.end(), target_group) == subscriber_groups.end()) {
                    subscriber_groups.push_back(target_group);
                }
                target_group_found_new++;
            } else {
                subscriber_groups = db_.get_subscribers_for_artist_name(artist.artist_name);
                if (subscriber_groups.empty()) {
                    subscriber_groups = db_.get_subscribers_for_artist(artist.artist_id, artist.platform);
                }
            }

            std::string platform_display = get_platform_full_name(artist.platform);

            // 1. 发送单独前置提示语：
            // 如果新专辑只有一首单曲，判定为该艺术家发了一首新单曲，其余均判定为发布新专辑
            bool is_single = (detail.tracks.size() == 1);
            std::string intro_text = is_single
                ? ("关注的艺术家【" + artist.artist_name + "】在【" + platform_display + "】发布了新单曲！")
                : ("关注的艺术家【" + artist.artist_name + "】在【" + platform_display + "】发布了新专辑！");

            // 2. 构造合并转发卡片节点 (使用 2854196306 支持自定义昵称)
            auto forward_nodes = build_album_forward_nodes(detail, "2854196306");

            // 3. 构造平台音乐分享 CQ 码及 NeroNet 未配置 musicSignUrl 时的纯文本链接降级
            std::string share_msg;
            std::string fallback_share_text;
            if (is_qq) {
                if (detail.tracks.size() == 1) {
                    share_msg = "[CQ:music,type=qq,id=" + std::to_string(detail.tracks[0].id) + "]";
                    fallback_share_text = "🎵 QQ音乐：https://y.qq.com/n/ryqq/songDetail/" + std::to_string(detail.tracks[0].id);
                } else {
                    std::string album_link = !detail.album_mid.empty()
                        ? ("https://y.qq.com/n/ryqq/albumDetail/" + detail.album_mid)
                        : ("https://y.qq.com/n/ryqq/albumDetail/" + std::to_string(detail.id));
                    share_msg = "[CQ:music,type=custom,url=" + album_link
                        + ",audio=" + escape_cq(album_link)
                        + ",title=" + escape_cq(detail.name)
                        + ",content=" + escape_cq(detail.artist_name)
                        + (!detail.pic_url.empty() ? (",image=" + escape_cq(detail.pic_url)) : "")
                        + "]";
                    fallback_share_text = "💿 QQ音乐专辑「" + detail.name + "」：" + album_link;
                }
            } else {
                if (detail.tracks.size() == 1) {
                    share_msg = "[CQ:music,type=163,id=" + std::to_string(detail.tracks[0].id) + "]";
                    fallback_share_text = "🎵 网易云音乐：https://music.163.com/#/song?id=" + std::to_string(detail.tracks[0].id);
                } else {
                    std::string audio_url = !detail.tracks.empty()
                        ? ("https://music.163.com/song/media/outer/url?id=" + std::to_string(detail.tracks[0].id) + ".mp3")
                        : ("https://music.163.com/#/album?id=" + std::to_string(detail.id));
                    share_msg = "[CQ:music,type=custom,url=https://music.163.com/#/album?id=" + std::to_string(detail.id)
                        + ",audio=" + escape_cq(audio_url)
                        + ",title=" + escape_cq(detail.name)
                        + ",content=" + escape_cq(detail.artist_name)
                        + (!detail.pic_url.empty() ? (",image=" + escape_cq(detail.pic_url)) : "")
                        + "]";
                    fallback_share_text = "💿 网易云音乐专辑「" + detail.name + "」：https://music.163.com/#/album?id=" + std::to_string(detail.id);
                }
            }

            for (int64_t gid : subscriber_groups) {
                if (!db_.is_group_allowed(gid)) {
                    continue;
                }
                push_queue.push_back(AlbumPushItem{
                    .gid = gid,
                    .intro_text = intro_text,
                    .forward_nodes = forward_nodes,
                    .share_msg = share_msg,
                    .fallback_share_text = fallback_share_text
                });
            }
        }
    }

    if (target_group != 0 && target_group_found_new == 0) {
        rpc_client_.send_group_msg(target_group, "𝐢 | 未查询到新歌");
        return;
    }

    if (!push_queue.empty()) {
        dispatch_push_queue(std::move(push_queue), 0);
    }
}

void MusicModule::dispatch_push_queue(std::vector<AlbumPushItem> queue, size_t index) {
    if (index >= queue.size()) {
        return;
    }

    const auto& item = queue[index];

    // 1. 发送前置文本通知 (如：关注的艺术家xxx发布了新专辑/新单曲！)
    rpc_client_.send_group_msg(item.gid, item.intro_text);

    // 2. 发送合并转发卡片
    // 为避免 OneBot 回包丢失卡死队列，设置 8 秒超时保护
    auto advance_called = std::make_shared<std::atomic<bool>>(false);
    auto timeout_timer = std::make_shared<boost::asio::steady_timer>(ioc_);

    auto advance_to_next = [this, queue, index, advance_called, timeout_timer]() mutable {
        if (!advance_called->exchange(true)) {
            boost::system::error_code ec;
            timeout_timer->cancel(ec);
            dispatch_push_queue(std::move(queue), index + 1);
        }
    };

    timeout_timer->expires_after(std::chrono::seconds(8));
    timeout_timer->async_wait([advance_to_next, index](const boost::system::error_code& ec) mutable {
        if (!ec) {
            std::cerr << "[MusicModule] Warning: Album push timed out at index " << index << ", advancing queue." << std::endl;
            advance_to_next();
        }
    });

    rpc_client_.send_group_forward_msg(item.gid, item.forward_nodes,
        [this, item, advance_to_next](bot::protocol::SendGroupMsgResult result) mutable {
            auto on_forward_completed = [this, item, advance_to_next]() mutable {
                // 3. 合并转发卡片发送完毕后，发送平台音乐分享卡片；若协议端未配置 musicSignUrl 等原因拒发，自动降级为链接
                rpc_client_.send_group_msg(item.gid, item.share_msg,
                    [this, item, advance_to_next](bot::protocol::SendGroupMsgResult share_res) mutable {
                        if (!share_res.success && !item.fallback_share_text.empty()) {
                            std::cerr << "[MusicModule] Failed to send music share card (" << share_res.error_message
                                      << "); falling back to share link." << std::endl;
                            rpc_client_.send_group_msg(item.gid, item.fallback_share_text,
                                [advance_to_next](bot::protocol::SendGroupMsgResult) mutable {
                                    advance_to_next();
                                });
                            return;
                        }
                        // 4. 当前新歌全部内容(前置文本+转发卡片+音乐分享)全部发送完毕后，才触发推送下一个！
                        advance_to_next();
                    });
            };

            if (!result.success) {
                std::cerr << "[MusicModule] Failed to send album forward card: " << result.error_message
                          << ". Retrying without images..." << std::endl;
                auto text_nodes = strip_cq_images(item.forward_nodes);
                rpc_client_.send_group_forward_msg(item.gid, text_nodes,
                    [on_forward_completed](bot::protocol::SendGroupMsgResult) mutable {
                        on_forward_completed();
                    });
                return;
            }

            on_forward_completed();
        });
}

bool MusicModule::handle_candidate_selection(const bot::protocol::GroupMessageEvent& event, const std::string& text) {
    std::lock_guard<std::mutex> lock(pending_mutex_);
    auto it = pending_selections_.find(event.group_id);
    if (it == pending_selections_.end()) {
        return false;
    }

    auto now = std::chrono::steady_clock::now();
    if (now > it->second.expire_at) {
        pending_selections_.erase(it);
        return false;
    }

    // 仅响应发起该操作的用户（避免群内其他成员发数字误触）
    if (event.user_id != it->second.user_id) {
        return false;
    }

    if (text == "取消" || text == "/取消" || text == ".取消") {
        pending_selections_.erase(it);
        rpc_client_.send_group_msg(event.group_id, "➥ | 操作已取消");
        return true;
    }

    if (it->second.type == PendingType::Unfollow) {
        // 取关冲突交互：支持 "all" / "ALL" / "全部"，或者序号多选 (如 "1 2 4")
        if (text == "all" || text == "ALL" || text == "全部") {
            auto candidates = it->second.candidates;
            std::string platform = it->second.platform;
            pending_selections_.erase(it);

            std::vector<std::pair<std::string, std::string>> removed;
            for (const auto& cand : candidates) {
                db_.remove_subscription_by_id(event.group_id, cand.id, cand.platform);
                std::string plat_tag = get_platform_display_tag(cand.platform);
                removed.push_back({plat_tag, cand.name});
            }
            rpc_client_.send_group_msg(event.group_id, format_unfollow_response(removed));
            return true;
        }

        // 解析可能的数字序号列表 (如 "1", "1 2", "1 2 4")
        std::istringstream iss(text);
        std::string token;
        std::vector<int> tokens;
        bool all_digits = true;
        while (iss >> token) {
            bool is_num = !token.empty() && std::all_of(token.begin(), token.end(), [](char c) {
                return std::isdigit(static_cast<unsigned char>(c));
            });
            if (!is_num) {
                all_digits = false;
                break;
            }
            try {
                tokens.push_back(std::stoi(token));
            } catch (...) {
                all_digits = false;
                break;
            }
        }

        if (all_digits && !tokens.empty()) {
            const auto& candidates = it->second.candidates;
            std::vector<int> selected_indices;
            std::vector<bool> seen(candidates.size(), false);
            bool out_of_range = false;

            for (int val : tokens) {
                int idx = val - 1;
                if (idx < 0 || idx >= static_cast<int>(candidates.size())) {
                    out_of_range = true;
                    break;
                }
                if (!seen[idx]) {
                    seen[idx] = true;
                    selected_indices.push_back(idx);
                }
            }

            if (out_of_range || selected_indices.empty()) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 序号无效，请重新输入");
                return true;
            }

            auto saved_candidates = it->second.candidates;
            std::string platform = it->second.platform;
            pending_selections_.erase(it);

            std::vector<std::pair<std::string, std::string>> removed;
            for (size_t i = 0; i < selected_indices.size(); ++i) {
                const auto& cand = saved_candidates[selected_indices[i]];
                db_.remove_subscription_by_id(event.group_id, cand.id, cand.platform);
                std::string plat_tag = get_platform_display_tag(cand.platform);
                removed.push_back({plat_tag, cand.name});
            }
            rpc_client_.send_group_msg(event.group_id, format_unfollow_response(removed));
            return true;
        }

        return false;
    }

    if (it->second.type == PendingType::Follow) {
        // 支持 "all" / "ALL" / "全部" 全部关注
        if (text == "all" || text == "ALL" || text == "全部") {
            auto candidates = it->second.candidates;
            std::string platform = it->second.platform;
            pending_selections_.erase(it);

            std::vector<std::pair<std::string, std::string>> added;
            std::vector<std::pair<std::string, std::string>> skipped;
            for (size_t i = 0; i < candidates.size(); ++i) {
                const auto& chosen = candidates[i];
                std::string chosen_plat = chosen.platform.empty() ? platform : chosen.platform;
                std::string item_tag = get_platform_display_tag(chosen_plat);
                if (db_.is_subscribed(event.group_id, chosen.id, chosen_plat)) {
                    skipped.push_back({item_tag, chosen.name});
                } else {
                    db_.add_subscription(event.group_id, chosen.id, chosen.name, chosen_plat, chosen.pic_url);
                    // 首次关注预热：将该艺术家历史前 15 张专辑记录为已推送，避免把历史专辑当新专辑推送刷屏
                    if (chosen_plat == "qqmusic" || chosen_plat == "qq") {
                        auto existing_albums = qqmusic_.get_artist_albums(chosen.id, chosen.name, chosen.pic_url, 15);
                        for (const auto& a : existing_albums) {
                            db_.record_pushed_album(a.id, chosen.id, a.name, a.publish_time, chosen_plat, chosen.name);
                        }
                    } else {
                        auto existing_albums = netease_->get_artist_albums(chosen.id, 15);
                        for (const auto& a : existing_albums) {
                            db_.record_pushed_album(a.id, chosen.id, a.name, a.publish_time, chosen_plat, chosen.name);
                        }
                    }
                    added.push_back({item_tag, chosen.name});
                }
            }

            rpc_client_.send_group_msg(event.group_id, format_follow_response(added, skipped));
            return true;
        }

        // 解析可能的数字序号列表 (如 "1", "1 2", "1 2 4")
        std::istringstream iss(text);
        std::string token;
        std::vector<int> tokens;
        bool all_digits = true;
        while (iss >> token) {
            bool is_num = !token.empty() && std::all_of(token.begin(), token.end(), [](char c) {
                return std::isdigit(static_cast<unsigned char>(c));
            });
            if (!is_num) {
                all_digits = false;
                break;
            }
            try {
                tokens.push_back(std::stoi(token));
            } catch (...) {
                all_digits = false;
                break;
            }
        }

        if (all_digits && !tokens.empty()) {
            const auto& candidates = it->second.candidates;
            std::vector<int> selected_indices;
            std::vector<bool> seen(candidates.size(), false);
            bool out_of_range = false;

            for (int val : tokens) {
                int idx = val - 1;
                if (idx < 0 || idx >= static_cast<int>(candidates.size())) {
                    out_of_range = true;
                    break;
                }
                if (!seen[idx]) {
                    seen[idx] = true;
                    selected_indices.push_back(idx);
                }
            }

            if (out_of_range || selected_indices.empty()) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 序号无效，请重新输入");
                return true;
            }

            auto saved_candidates = it->second.candidates;
            std::string platform = it->second.platform;
            pending_selections_.erase(it);

            std::vector<std::pair<std::string, std::string>> added;
            std::vector<std::pair<std::string, std::string>> skipped;
            for (size_t i = 0; i < selected_indices.size(); ++i) {
                const auto& chosen = saved_candidates[selected_indices[i]];
                std::string chosen_plat = chosen.platform.empty() ? platform : chosen.platform;
                std::string item_tag = get_platform_display_tag(chosen_plat);
                if (db_.is_subscribed(event.group_id, chosen.id, chosen_plat)) {
                    skipped.push_back({item_tag, chosen.name});
                } else {
                    db_.add_subscription(event.group_id, chosen.id, chosen.name, chosen_plat, chosen.pic_url);
                    // 首次关注预热：将该艺术家历史前 15 张专辑记录为已推送，避免把历史专辑当新专辑推送刷屏
                    if (chosen_plat == "qqmusic" || chosen_plat == "qq") {
                        auto existing_albums = qqmusic_.get_artist_albums(chosen.id, chosen.name, chosen.pic_url, 15);
                        for (const auto& a : existing_albums) {
                            db_.record_pushed_album(a.id, chosen.id, a.name, a.publish_time, chosen_plat, chosen.name);
                        }
                    } else {
                        auto existing_albums = netease_->get_artist_albums(chosen.id, 15);
                        for (const auto& a : existing_albums) {
                            db_.record_pushed_album(a.id, chosen.id, a.name, a.publish_time, chosen_plat, chosen.name);
                        }
                    }
                    added.push_back({item_tag, chosen.name});
                }
            }

            rpc_client_.send_group_msg(event.group_id, format_follow_response(added, skipped));
            return true;
        }

        return false;
    }

    if (it->second.type == PendingType::SelectPlaylist) {
        // 群歌单消歧仅支持单选，拒绝 all/全部 或多选
        if (text == "all" || text == "ALL" || text == "全部") {
            rpc_client_.send_group_msg(event.group_id, "✕ | 群歌单仅支持单选，请输入单个序号或回复「取消」");
            return true;
        }

        std::istringstream iss(text);
        std::string token;
        std::vector<int> tokens;
        bool all_digits = true;
        while (iss >> token) {
            bool is_num = !token.empty() && std::all_of(token.begin(), token.end(), [](char c) {
                return std::isdigit(static_cast<unsigned char>(c));
            });
            if (!is_num) {
                all_digits = false;
                break;
            }
            try {
                tokens.push_back(std::stoi(token));
            } catch (...) {
                all_digits = false;
                break;
            }
        }

        if (all_digits && !tokens.empty()) {
            if (tokens.size() > 1) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 群歌单仅支持单选，请输入单个序号或回复「取消」");
                return true;
            }
            int idx = tokens[0] - 1;
            if (idx < 0 || idx >= static_cast<int>(it->second.playlist_candidates.size())) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 序号无效，请重新输入");
                return true;
            }
            auto chosen = it->second.playlist_candidates[idx];
            int64_t target_group = it->second.target_group;
            std::string platform = it->second.platform;
            pending_selections_.erase(it);

            db_.set_group_playlist(target_group, platform, chosen.id, chosen.name);
            rpc_client_.send_group_msg(event.group_id,
                "➥ | 已将群歌单设置为：「" + chosen.name + "」（" + get_platform_full_name(platform) + "）");
            return true;
        }
        return false;
    }

    if (it->second.type == PendingType::AddSong) {
        std::vector<int> selected_indices;
        const auto& songs = it->second.song_candidates;

        if (text == "all" || text == "ALL" || text == "全部") {
            for (size_t i = 0; i < songs.size(); ++i) {
                selected_indices.push_back(static_cast<int>(i));
            }
        } else {
            std::istringstream iss(text);
            std::string token;
            std::vector<int> tokens;
            bool all_digits = true;
            while (iss >> token) {
                bool is_num = !token.empty() && std::all_of(token.begin(), token.end(), [](char c) {
                    return std::isdigit(static_cast<unsigned char>(c));
                });
                if (!is_num) {
                    all_digits = false;
                    break;
                }
                try {
                    tokens.push_back(std::stoi(token));
                } catch (...) {
                    all_digits = false;
                    break;
                }
            }
            if (!all_digits || tokens.empty()) {
                return false;
            }
            std::vector<bool> seen(songs.size(), false);
            for (int val : tokens) {
                int idx = val - 1;
                if (idx < 0 || idx >= static_cast<int>(songs.size())) {
                    rpc_client_.send_group_msg(event.group_id, "✕ | 序号无效，请重新输入");
                    return true;
                }
                if (!seen[idx]) {
                    seen[idx] = true;
                    selected_indices.push_back(idx);
                }
            }
        }

        auto saved_songs = it->second.song_candidates;
        int64_t playlist_id = it->second.playlist_id;
        std::string playlist_name = it->second.playlist_name;
        std::string platform = it->second.platform;
        int64_t target_group = it->second.target_group;
        pending_selections_.erase(it);

        auto acc_opt = db_.get_group_netease_account(target_group);
        std::string cookie = acc_opt.has_value() ? acc_opt->cookie : "";
        std::string plat_tag = get_platform_display_tag(platform);

        std::vector<std::pair<std::string, std::string>> added;
        std::vector<std::pair<std::string, std::string>> skipped;
        std::vector<std::pair<std::string, std::string>> failed;
        for (int idx : selected_indices) {
            const auto& s = saved_songs[idx];
            std::string label = s.name + (!s.artist_name.empty() ? (" - " + s.artist_name) : "");
            auto res = netease_->add_song_to_playlist(playlist_id, s.id, cookie);
            if (res == AddTrackResult::Added) {
                added.push_back({plat_tag, label});
            } else if (res == AddTrackResult::AlreadyExists) {
                skipped.push_back({plat_tag, label});
            } else {
                failed.push_back({plat_tag, label});
            }
        }

        rpc_client_.send_group_msg(event.group_id, format_add_songs_response(playlist_name, added, skipped, failed));
        return true;
    }

    return false;
}

bool MusicModule::handle_private_playlist_selection(int64_t user_id, const std::string& text) {
    std::lock_guard<std::mutex> lock(pending_mutex_);
    auto it = pending_private_selections_.find(user_id);
    if (it == pending_private_selections_.end()) {
        return false;
    }

    auto now = std::chrono::steady_clock::now();
    if (now > it->second.expire_at) {
        pending_private_selections_.erase(it);
        return false;
    }

    if (text == "取消" || text == "/取消" || text == ".取消" || text == "cancel" || text == "/cancel") {
        pending_private_selections_.erase(it);
        rpc_client_.send_private_msg(user_id, "➥ | 操作已取消");
        return true;
    }

    if (text == "all" || text == "ALL" || text == "全部") {
        rpc_client_.send_private_msg(user_id, "✕ | 群歌单仅支持单选，请输入单个序号或回复「取消」");
        return true;
    }

    std::istringstream iss(text);
    std::string token;
    std::vector<int> tokens;
    bool all_digits = true;
    while (iss >> token) {
        bool is_num = !token.empty() && std::all_of(token.begin(), token.end(), [](char c) {
            return std::isdigit(static_cast<unsigned char>(c));
        });
        if (!is_num) {
            all_digits = false;
            break;
        }
        try {
            tokens.push_back(std::stoi(token));
        } catch (...) {
            all_digits = false;
            break;
        }
    }

    if (all_digits && !tokens.empty()) {
        if (tokens.size() > 1) {
            rpc_client_.send_private_msg(user_id, "✕ | 群歌单仅支持单选，请输入单个序号或回复「取消」");
            return true;
        }
        int idx = tokens[0] - 1;
        if (idx < 0 || idx >= static_cast<int>(it->second.playlist_candidates.size())) {
            rpc_client_.send_private_msg(user_id, "✕ | 序号无效，请重新输入");
            return true;
        }
        auto chosen = it->second.playlist_candidates[idx];
        int64_t target_group = it->second.target_group;
        std::string platform = it->second.platform;
        pending_private_selections_.erase(it);

        db_.set_group_playlist(target_group, platform, chosen.id, chosen.name);
        rpc_client_.send_private_msg(user_id,
            "➥ | 已将群 " + std::to_string(target_group) + " 的群歌单设置为：「" + chosen.name + "」（" + get_platform_full_name(platform) + "）");
        return true;
    }

    return false;
}

bool MusicModule::handle_group_playlist_command(int64_t sender_user_id, int64_t reply_group_id, const std::string& arg_text) {
    auto send_reply = [&](const std::string& msg) {
        if (reply_group_id > 0) {
            rpc_client_.send_group_msg(reply_group_id, msg);
        } else {
            rpc_client_.send_private_msg(sender_user_id, msg);
        }
    };
    auto send_forward = [&](const std::vector<bot::protocol::ForwardNode>& nodes) {
        if (reply_group_id > 0) {
            rpc_client_.send_group_forward_msg(reply_group_id, nodes);
        } else {
            rpc_client_.send_private_forward_msg(sender_user_id, nodes);
        }
    };

    if (!db_.is_admin(sender_user_id)) {
        send_reply("✕ | 权限不足：仅限管理员设置群歌单");
        return true;
    }

    // 检查是否有未完成的交互选择
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        auto now = std::chrono::steady_clock::now();
        if (reply_group_id > 0) {
            auto it = pending_selections_.find(reply_group_id);
            if (it != pending_selections_.end()) {
                if (now <= it->second.expire_at) {
                    send_reply("𝐢 | 请先完成或回复「取消」当前操作");
                    return true;
                }
                pending_selections_.erase(it);
            }
        } else {
            auto it = pending_private_selections_.find(sender_user_id);
            if (it != pending_private_selections_.end()) {
                if (now <= it->second.expire_at) {
                    send_reply("𝐢 | 请先完成或回复「取消」当前操作");
                    return true;
                }
                pending_private_selections_.erase(it);
            }
        }
    }

    bool single_mode = db_.is_single_group_mode();
    int64_t target_group = 0;
    std::string rest = trim(arg_text);

    if (single_mode) {
        target_group = (reply_group_id > 0) ? reply_group_id : db_.get_single_group_id();
        if (target_group <= 0) {
            send_reply("✕ | 当前处于单群模式但尚未绑定保留群号，请先发送 /单群模式 设置群号");
            return true;
        }
    } else {
        if (rest.empty()) {
            send_reply("𝐢 | 用法：/群歌单 <QQ群号> [音乐平台] <歌单名>");
            return true;
        }
        std::istringstream iss(rest);
        std::string gid_token;
        iss >> gid_token;
        bool all_digits = !gid_token.empty() && std::all_of(gid_token.begin(), gid_token.end(), [](unsigned char c) {
            return std::isdigit(c) != 0;
        });
        if (all_digits) {
            try {
                target_group = std::stoll(gid_token);
            } catch (...) {
                target_group = 0;
            }
        }
        if (!all_digits || target_group <= 10000) {
            send_reply("𝐢 | 用法：/群歌单 <QQ群号> [音乐平台] <歌单名>");
            return true;
        }
        if (!is_bot_in_group(target_group)) {
            send_reply("✕ | 机器人未入群，无法为该群设置群歌单");
            return true;
        }
        rest = trim(rest.substr(gid_token.size()));
    }

    if (rest.empty()) {
        send_reply(single_mode
            ? "𝐢 | 用法：/群歌单 [音乐平台] <歌单名>"
            : "𝐢 | 用法：/群歌单 <QQ群号> [音乐平台] <歌单名>");
        return true;
    }

    // 解析可选音乐平台参数
    std::string platform = "netease";
    {
        std::istringstream iss(rest);
        std::string first_tok;
        iss >> first_tok;
        std::string parsed_plat = parse_optional_platform_token(first_tok);
        if (!parsed_plat.empty()) {
            platform = parsed_plat;
            rest = trim(rest.substr(first_tok.size()));
        }
    }

    std::string playlist_name = strip_surrounding_quotes(rest);
    if (playlist_name.empty()) {
        send_reply(single_mode
            ? "𝐢 | 用法：/群歌单 [音乐平台] <歌单名>"
            : "𝐢 | 用法：/群歌单 <QQ群号> [音乐平台] <歌单名>");
        return true;
    }

    if (platform != "netease") {
        send_reply("✕ | 暂不支持 " + get_platform_full_name(platform) + " 歌单管理（当前仅支持网易云音乐）");
        return true;
    }

    // 查询目标群绑定的网易云账号
    auto acc_opt = db_.get_group_netease_account(target_group);
    if (!acc_opt.has_value() || acc_opt->cookie.empty()) {
        send_reply("✕ | 该群尚未登录网易云音乐账号，请先使用 /登录 进行授权");
        return true;
    }

    int64_t uid = acc_opt->account_uid;
    if (uid <= 0) {
        auto status = netease_->check_login_status(acc_opt->cookie);
        if (!status.is_logged_in || status.user_id <= 0) {
            send_reply("✕ | 网易云账号登录态已失效，请重新 /登录");
            return true;
        }
        uid = status.user_id;
    }

    auto all_playlists = netease_->get_user_playlists(uid, acc_opt->cookie);
    std::vector<PlaylistInfo> matched;
    for (const auto& p : all_playlists) {
        if (p.name == playlist_name) {
            matched.push_back(p);
        }
    }

    if (matched.empty()) {
        // 当前账号没有该名字的歌单 -> 默认创建一个新歌单
        auto created = netease_->create_playlist(playlist_name, acc_opt->cookie);
        if (!created.has_value() || created->id <= 0) {
            send_reply("✕ | 创建歌单「" + playlist_name + "」失败，请检查网易云账号状态或稍后重试");
            return true;
        }
        db_.set_group_playlist(target_group, platform, created->id, created->name);
        send_reply("➥ | 当前账号未找到同名歌单，已自动创建并设为群歌单：「" + created->name + "」（" + get_platform_full_name(platform) + "）");
        return true;
    }

    if (matched.size() == 1) {
        db_.set_group_playlist(target_group, platform, matched[0].id, matched[0].name);
        send_reply("➥ | 已将群歌单设置为：「" + matched[0].name + "」（" + get_platform_full_name(platform) + "）");
        return true;
    }

    // 多个重名歌单 -> 构造合并转发卡片供管理员单选
    std::vector<bot::protocol::ForwardNode> nodes;
    for (size_t i = 0; i < matched.size(); ++i) {
        auto& pl = matched[i];
        auto previews = netease_->get_playlist_preview_tracks(pl.id, 2, acc_opt->cookie);
        pl.preview_tracks = previews;

        std::string content = pl.name;
        if (!pl.cover_url.empty()) {
            content += "\n[CQ:image,file=" + pl.cover_url + "]";
        }
        if (previews.empty()) {
            content += "\n<暂无音乐>";
        } else {
            for (size_t j = 0; j < previews.size() && j < 2; ++j) {
                const auto& tr = previews[j];
                std::string artist_disp = truncate_artist_preview(tr.artist_name, 18);
                content += "\n" + std::to_string(j + 1) + ". ";
                if (!artist_disp.empty()) {
                    content += artist_disp + " - " + tr.name;
                } else {
                    content += tr.name;
                }
            }
        }

        bot::protocol::ForwardNode node;
        node.data.name = "候选歌单 #" + std::to_string(i + 1);
        node.data.uin = "2854196306";
        node.data.content = std::move(content);
        nodes.push_back(std::move(node));
    }

    send_forward(nodes);
    send_reply("❐ | 找到多个重名歌单，请回复序号进行单选（不可多选），或回复「取消」中止操作");

    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        PendingSelection sel;
        sel.user_id = sender_user_id;
        sel.target_group = target_group;
        sel.type = PendingType::SelectPlaylist;
        sel.platform = platform;
        sel.playlist_candidates = std::move(matched);
        sel.expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        if (reply_group_id > 0) {
            pending_selections_[reply_group_id] = std::move(sel);
        } else {
            pending_private_selections_[sender_user_id] = std::move(sel);
        }
    }
    return true;
}

bool MusicModule::handle_group_message(const bot::protocol::GroupMessageEvent& event) {
    if (event.self_id > 0) {
        rpc_client_.set_self_id(event.self_id);
    }
    add_known_group(event.group_id);
    if (!db_.is_group_allowed(event.group_id)) {
        return false;
    }
    std::string text = trim(event.raw_message);
    if (text.empty()) return false;

    // 拦截群聊中的登录与管理员指令：全部静默处理，不回复
    if (text == "/登录" || text == ".登录" || text == "/login" || text == ".login" ||
        text == "/网易云登录" || text == ".网易云登录" || text == "/扫码登录" || text == ".扫码登录" ||
        text.rfind("/登录", 0) == 0 || text.rfind(".登录", 0) == 0 ||
        text.rfind("/login", 0) == 0 || text.rfind(".login", 0) == 0) {
        return true;
    }

    if (text == "/管理员" || text == ".管理员" || text == "/admin" || text == ".admin" ||
        text.rfind("/管理员", 0) == 0 || text.rfind(".管理员", 0) == 0 ||
        text.rfind("/admin", 0) == 0 || text.rfind(".admin", 0) == 0 ||
        text == "/单群模式" || text == ".单群模式" || text == "/多群模式" || text == ".多群模式") {
        return true;
    }

    if (text == "/账号状态" || text == ".账号状态" || text == "/登录状态" || text == ".登录状态" ||
        text == "/退出登录" || text == ".退出登录" || text == "/logout" || text == ".logout" ||
        text.rfind("/账号状态", 0) == 0 || text.rfind(".账号状态", 0) == 0 ||
        text.rfind("/退出登录", 0) == 0 || text.rfind(".退出登录", 0) == 0) {
        return true;
    }

    if (text == "/共享账号" || text == ".共享账号" ||
        text.rfind("/共享账号", 0) == 0 || text.rfind(".共享账号", 0) == 0) {
        return true;
    }

    // 0. 优先检查并处理群成员回复候选数字 (1-5) 或 取消
    if (handle_candidate_selection(event, text)) {
        return true;
    }

    // 1. 指令：/关注 [平台] <名字>
    bool is_sub_cmd = false;
    std::string arg_str;
    if (text.rfind("/关注", 0) == 0 || text.rfind(".关注", 0) == 0) {
        // 排除 /关注列表 和已弃用的 /关注艺术家
        if (text != "/关注列表" && text != ".关注列表" &&
            text.rfind("/关注列表", 0) != 0 && text.rfind(".关注列表", 0) != 0 &&
            text.rfind("/关注艺术家", 0) != 0 && text.rfind(".关注艺术家", 0) != 0) {
            std::string prefix = (text[0] == '/') ? "/关注" : ".关注";
            arg_str = trim(text.substr(prefix.length()));
            is_sub_cmd = true;
        }
    }

    if (is_sub_cmd) {
        // 检查当前群是否还有上一个未确认关注或取消的候选操作
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            auto it = pending_selections_.find(event.group_id);
            if (it != pending_selections_.end()) {
                auto now = std::chrono::steady_clock::now();
                if (now <= it->second.expire_at) {
                    rpc_client_.send_group_msg(event.group_id, "𝐢 | 请先完成或回复「取消」当前操作");
                    return true;
                } else {
                    // 已超时，移除过期状态
                    pending_selections_.erase(it);
                }
            }
        }

        if (arg_str.empty()) {
            rpc_client_.send_group_msg(event.group_id, "𝐢 | 用法：/关注 [平台] <名字>");
            return true;
        }

        // 解析 [平台] 与 <艺术家名字>
        std::string platform = "netease";
        std::string artist_name = arg_str;

        auto space_pos = arg_str.find_first_of(" \t");
        if (space_pos != std::string::npos) {
            std::string first_token = arg_str.substr(0, space_pos);
            std::string second_token = trim(arg_str.substr(space_pos + 1));
            std::string lower_token = to_lower(first_token);

            if (lower_token == "netease" || lower_token == "wyy" || lower_token == "163" ||
                lower_token == "网易云" || lower_token == "网易云音乐") {
                platform = "netease";
                artist_name = second_token;
            } else if (lower_token == "qqmusic" || lower_token == "qq" || lower_token == "qq音乐" || lower_token == "tx") {
                platform = "qqmusic";
                artist_name = second_token;
            } else if (lower_token == "kugou" || lower_token == "酷狗" ||
                       lower_token == "kuwo" || lower_token == "酷我" ||
                       lower_token == "spotify" || lower_token == "bilibili" || lower_token == "b站") {
                rpc_client_.send_group_msg(event.group_id, "✕ | 暂不支持该平台（目前仅支持网易云与QQ音乐）");
                return true;
            } else {
                // 第一个词非已知平台标识，将完整输入作为艺术家名称，平台默认网易云
                platform = "netease";
                artist_name = arg_str;
            }
        }

        if (artist_name.empty()) {
            rpc_client_.send_group_msg(event.group_id, "𝐢 | 用法：/关注 [平台] <名字>");
            return true;
        }

        if (platform != "netease" && platform != "qqmusic") {
            rpc_client_.send_group_msg(event.group_id, "✕ | 暂不支持该平台（目前仅支持网易云与QQ音乐）");
            return true;
        }

        // 搜索候选艺术家列表 (包含头像与最热代表曲，无曲目则返回<无>)
        std::vector<ArtistCandidate> candidates;
        if (platform == "qqmusic") {
            candidates = qqmusic_.search_candidates(artist_name, 5);
        } else {
            candidates = netease_->search_candidates(artist_name, 5);
        }

        if (candidates.empty()) {
            rpc_client_.send_group_msg(event.group_id, "✕ | 未找到相关艺术家");
            return true;
        }

        // 记录交互状态并设置 60 秒超时
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            PendingSelection pending;
            pending.user_id = event.user_id;
            pending.type = PendingType::Follow;
            pending.platform = platform;
            for (auto& c : candidates) {
                c.platform = platform;
            }
            pending.candidates = candidates;
            pending.expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            pending_selections_[event.group_id] = std::move(pending);
        }

        // 构造合并转发卡片节点 (仅包含候选艺术家 #1 ~ #N)
        std::vector<bot::protocol::ForwardNode> forward_nodes;

        // 各候选艺术家的详细图文信息 (艺术家名字 (ID) -> 艺术家图片 -> 相关音乐)
        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& cand = candidates[i];
            bot::protocol::ForwardNode node;
            node.data.name = "候选艺术家 #" + std::to_string(i + 1);
            node.data.uin = "2854196306";

            std::ostringstream node_oss;
            node_oss << cand.name << " (ID: " << cand.id << ")";
            if (!cand.pic_url.empty()) {
                node_oss << "\n[CQ:image,file=" << cand.pic_url << "]";
            }
            node_oss << "\n相关音乐：" << cand.top_song;
            node.data.content = node_oss.str();
            forward_nodes.push_back(std::move(node));
        }

        // 1. 先发送群合并转发卡片 (卡片内展示各候选艺术家信息)
        // 2. 待确认转发卡片发出后，再在群内发送轻量提示语。若因网络/图片加载失败，自动回退为纯文字卡片
        rpc_client_.send_group_forward_msg(event.group_id, forward_nodes,
            [this, group_id = event.group_id, forward_nodes](bot::protocol::SendGroupMsgResult result) {
                if (!result.success) {
                    std::cerr << "[MusicModule] Failed to send forward card: " << result.error_message
                              << " (retcode: " << result.retcode << "). Retrying without images..." << std::endl;
                    auto text_only_nodes = strip_cq_images(forward_nodes);
                    rpc_client_.send_group_forward_msg(group_id, text_only_nodes,
                        [this, group_id](bot::protocol::SendGroupMsgResult retry_res) {
                            if (!retry_res.success) {
                                std::cerr << "[MusicModule] Fallback forward card also failed: " << retry_res.error_message << std::endl;
                                {
                                    std::lock_guard<std::mutex> lock(pending_mutex_);
                                    pending_selections_.erase(group_id);
                                }
                                rpc_client_.send_group_msg(group_id, "✕ | 发送候选卡片失败，请稍后重试");
                                return;
                            }
                            {
                                std::lock_guard<std::mutex> lock(pending_mutex_);
                                auto it = pending_selections_.find(group_id);
                                if (it != pending_selections_.end()) {
                                    it->second.expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                                }
                            }
                            rpc_client_.send_group_msg(group_id, "❐ | 确定需要关注的艺术家\n➫「序号 / all / 取消」");
                        });
                    return;
                }

                {
                    std::lock_guard<std::mutex> lock(pending_mutex_);
                    auto it = pending_selections_.find(group_id);
                    if (it != pending_selections_.end()) {
                        it->second.expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    }
                }
                rpc_client_.send_group_msg(group_id, "❐ | 确定需要关注的艺术家\n➫「序号 / all / 取消」");
            });

        return true;
    }

    // 2. 指令：/取关 [平台] <名字>
    bool is_unsub_cmd = false;
    std::string unsub_arg;
    if (text.rfind("/取关", 0) == 0 || text.rfind(".取关", 0) == 0) {
        // 排除已弃用的 /取关艺术家
        if (text.rfind("/取关艺术家", 0) != 0 && text.rfind(".取关艺术家", 0) != 0) {
            std::string prefix = (text[0] == '/') ? "/取关" : ".取关";
            unsub_arg = trim(text.substr(prefix.length()));
            is_unsub_cmd = true;
        }
    }

    if (is_unsub_cmd) {
        // 检查当前群是否还有上一个未确认关注或取关的候选操作
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            auto it = pending_selections_.find(event.group_id);
            if (it != pending_selections_.end()) {
                auto now = std::chrono::steady_clock::now();
                if (now <= it->second.expire_at) {
                    rpc_client_.send_group_msg(event.group_id, "𝐢 | 请先完成或回复「取消」当前操作");
                    return true;
                } else {
                    // 已超时，移除过期状态
                    pending_selections_.erase(it);
                }
            }
        }

        if (unsub_arg.empty()) {
            rpc_client_.send_group_msg(event.group_id, "𝐢 | 用法：/取关 [平台] <名字>");
            return true;
        }

        // 解析 [平台] 与 <艺术家名字>
        std::string platform = "";
        std::string artist_name = unsub_arg;

        auto space_pos = unsub_arg.find_first_of(" \t");
        if (space_pos != std::string::npos) {
            std::string first_token = unsub_arg.substr(0, space_pos);
            std::string second_token = trim(unsub_arg.substr(space_pos + 1));
            std::string lower_token = to_lower(first_token);

            if (lower_token == "netease" || lower_token == "wyy" || lower_token == "163" ||
                lower_token == "网易云" || lower_token == "网易云音乐") {
                platform = "netease";
                artist_name = second_token;
            } else if (lower_token == "qqmusic" || lower_token == "qq" || lower_token == "qq音乐" || lower_token == "tx") {
                platform = "qqmusic";
                artist_name = second_token;
            } else if (lower_token == "kugou" || lower_token == "酷狗" ||
                       lower_token == "kuwo" || lower_token == "酷我" ||
                       lower_token == "spotify" || lower_token == "bilibili" || lower_token == "b站") {
                platform = lower_token;
                artist_name = second_token;
            } else {
                // 第一个词非已知平台标识，整体作为艺术家名称
                platform = "";
                artist_name = unsub_arg;
            }
        }

        if (artist_name.empty()) {
            rpc_client_.send_group_msg(event.group_id, "𝐢 | 用法：/取关 [平台] <名字>");
            return true;
        }

        // 查询符合条件的订阅记录
        auto matched = db_.find_subscriptions(event.group_id, artist_name, platform);

        if (matched.empty()) {
            rpc_client_.send_group_msg(event.group_id, "✕ | 未关注该艺术家");
            return true;
        }

        if (matched.size() == 1) {
            // 唯一匹配，直接取关
            db_.remove_subscription_by_id(event.group_id, matched[0].artist_id, matched[0].platform);
            std::string plat_tag = get_platform_display_tag(matched[0].platform);
            std::vector<std::pair<std::string, std::string>> removed = {{plat_tag, matched[0].artist_name}};
            rpc_client_.send_group_msg(event.group_id, format_unfollow_response(removed));
            return true;
        }

        // 存在多个同名/冲突艺术家订阅，提取并展示合并转发卡片
        std::vector<ArtistCandidate> candidates;
        for (const auto& sub : matched) {
            ArtistCandidate cand;
            cand.id = sub.artist_id;
            cand.name = sub.artist_name;
            cand.platform = sub.platform;
            if (sub.platform == "qqmusic" || sub.platform == "qq") {
                cand.pic_url = sub.pic_url.empty() ? qqmusic_.get_artist_pic_url(sub.artist_id, sub.artist_name, sub.pic_url) : sub.pic_url;
                cand.top_song = qqmusic_.get_artist_top_song(sub.artist_id, sub.artist_name, sub.pic_url);
            } else {
                cand.pic_url = sub.pic_url.empty() ? netease_->get_artist_pic_url(sub.artist_id) : sub.pic_url;
                cand.top_song = netease_->get_artist_top_song(sub.artist_id);
            }
            candidates.push_back(std::move(cand));
        }

        // 记录取关待确认交互状态 (60 秒超时)
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            PendingSelection pending;
            pending.user_id = event.user_id;
            pending.type = PendingType::Unfollow;
            pending.platform = platform;
            pending.candidates = candidates;
            pending.expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            pending_selections_[event.group_id] = std::move(pending);
        }

        std::vector<bot::protocol::ForwardNode> forward_nodes;

        // 各候选艺术家的详细图文信息 (与关注卡片格式完全一致，仅包含候选艺术家 #1 ~ #N)
        for (size_t i = 0; i < candidates.size(); ++i) {
            const auto& cand = candidates[i];
            bot::protocol::ForwardNode node;
            node.data.name = "候选艺术家 #" + std::to_string(i + 1);
            node.data.uin = "2854196306";

            std::ostringstream node_oss;
            node_oss << cand.name << " (ID: " << cand.id << ")";
            if (!cand.pic_url.empty()) {
                node_oss << "\n[CQ:image,file=" << cand.pic_url << "]";
            }
            node_oss << "\n相关音乐：" << cand.top_song;
            node.data.content = node_oss.str();
            forward_nodes.push_back(std::move(node));
        }

        // 1. 发送合并转发卡片
        // 2. 待确认转发卡片发出后，发送提示语。若因网络/图片加载失败，自动回退为纯文字卡片
        rpc_client_.send_group_forward_msg(event.group_id, forward_nodes,
            [this, group_id = event.group_id, forward_nodes](bot::protocol::SendGroupMsgResult result) {
                if (!result.success) {
                    std::cerr << "[MusicModule] Failed to send conflict card: " << result.error_message
                              << " (retcode: " << result.retcode << "). Retrying without images..." << std::endl;
                    auto text_only_nodes = strip_cq_images(forward_nodes);
                    rpc_client_.send_group_forward_msg(group_id, text_only_nodes,
                        [this, group_id](bot::protocol::SendGroupMsgResult retry_res) {
                            if (!retry_res.success) {
                                std::cerr << "[MusicModule] Fallback conflict card also failed: " << retry_res.error_message << std::endl;
                                {
                                    std::lock_guard<std::mutex> lock(pending_mutex_);
                                    pending_selections_.erase(group_id);
                                }
                                rpc_client_.send_group_msg(group_id, "✕ | 发送冲突卡片失败，请稍后重试");
                                return;
                            }
                            {
                                std::lock_guard<std::mutex> lock(pending_mutex_);
                                auto it = pending_selections_.find(group_id);
                                if (it != pending_selections_.end()) {
                                    it->second.expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                                }
                            }
                            rpc_client_.send_group_msg(group_id, "❐ | 确定需要取关的艺术家\n➫「序号 / all / 取消」");
                        });
                    return;
                }

                {
                    std::lock_guard<std::mutex> lock(pending_mutex_);
                    auto it = pending_selections_.find(group_id);
                    if (it != pending_selections_.end()) {
                        it->second.expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
                    }
                }
                rpc_client_.send_group_msg(group_id, "❐ | 确定需要取关的艺术家\n➫「序号 / all / 取消」");
            });

        return true;
    }

    // 3. 指令：/关注列表
    if (text == "/关注列表" || text == ".关注列表") {
        auto subs = db_.get_group_subscriptions(event.group_id);
        if (subs.empty()) {
            rpc_client_.send_group_msg(event.group_id, "✕ | 当前暂无关注\n➫ 「/关注 [平台] <名字>」 添加");
            return true;
        }

        std::vector<bot::protocol::ForwardNode> forward_nodes;

        // 10 个艺术家组成一页，单页时转发人显示为“关注列表”，多页时为“关注列表页 #x”，展示格式为 [平台]艺术家名 (不展示ID)
        const size_t page_size = 10;
        size_t total_pages = (subs.size() + page_size - 1) / page_size;

        for (size_t p = 0; p < total_pages; ++p) {
            bot::protocol::ForwardNode page_node;
            page_node.data.name = (total_pages == 1) ? "关注列表" : ("关注列表页 #" + std::to_string(p + 1));
            page_node.data.uin = "2854196306";

            std::ostringstream page_oss;
            size_t start_idx = p * page_size;
            size_t end_idx = std::min(start_idx + page_size, subs.size());

            for (size_t i = start_idx; i < end_idx; ++i) {
                if (i > start_idx) {
                    page_oss << "\n";
                }
                std::string plat_tag = get_platform_display_tag(subs[i].platform);
                page_oss << "[" << plat_tag << "]" << subs[i].artist_name;
            }

            page_node.data.content = page_oss.str();
            forward_nodes.push_back(std::move(page_node));
        }

        rpc_client_.send_group_forward_msg(event.group_id, forward_nodes);
        return true;
    }

    // 3.5 指令：/查新歌 /检查新歌 /查歌 /新歌 /更新
    if (text == "/查新歌" || text == ".查新歌" ||
        text == "/检查新歌" || text == ".检查新歌" ||
        text == "/查歌" || text == ".查歌" ||
        text == "/新歌" || text == ".新歌" ||
        text == "/更新" || text == ".更新") {
        check_new_albums_once(event.group_id);
        return true;
    }

    // 4. 指令：/日推 [开启/关闭/状态/结算/重置] 或 /每日推荐
    if (text == "/日推" || text == ".日推" || text == "/每日推荐" || text == ".每日推荐" ||
        text.rfind("/日推", 0) == 0 || text.rfind(".日推", 0) == 0 ||
        text.rfind("/每日推荐", 0) == 0 || text.rfind(".每日推荐", 0) == 0) {

        std::string sub_arg;
        if (text.rfind("/日推", 0) == 0) sub_arg = trim(text.substr(7));
        else if (text.rfind(".日推", 0) == 0) sub_arg = trim(text.substr(7));
        else if (text.rfind("/每日推荐", 0) == 0) sub_arg = trim(text.substr(13));
        else if (text.rfind(".每日推荐", 0) == 0) sub_arg = trim(text.substr(13));

        bool is_admin_only_sub = (
            sub_arg == "开启" || sub_arg == "on" || sub_arg == "enable" || sub_arg == "start" ||
            sub_arg == "关闭" || sub_arg == "off" || sub_arg == "disable" || sub_arg == "stop" ||
            sub_arg == "重置" || sub_arg == "恢复" || sub_arg == "reset" ||
            sub_arg == "结算" || sub_arg == "eval" ||
            sub_arg == "推送时间" || sub_arg.rfind("推送时间", 0) == 0 ||
            sub_arg == "结算时间" || sub_arg.rfind("结算时间", 0) == 0 ||
            sub_arg == "更新时间" || sub_arg.rfind("更新时间", 0) == 0
        );

        if (is_admin_only_sub && !db_.is_admin(event.user_id)) {
            rpc_client_.send_group_msg(event.group_id, "✕ | 权限不足，需管理员操作");
            return true;
        }

        if (sub_arg == "开启" || sub_arg == "on" || sub_arg == "enable" || sub_arg == "start") {
            db_.set_daily_music_enabled(event.group_id, true);
            rpc_client_.send_group_msg(event.group_id, "➥ | 已开启本群每日音乐推荐");
            return true;
        } else if (sub_arg == "关闭" || sub_arg == "off" || sub_arg == "disable" || sub_arg == "stop") {
            db_.set_daily_music_enabled(event.group_id, false);
            rpc_client_.send_group_msg(event.group_id, "➥ | 已关闭本群每日音乐推荐");
            return true;
        } else if (sub_arg == "当前设置" || sub_arg == "设置" || sub_arg == "config") {
            bool enabled = db_.is_daily_music_enabled(event.group_id);
            auto time_cfg = db_.get_daily_music_time_config();
            std::string msg = "❐ | 每日音乐推荐 [" + std::string(enabled ? "ON" : "OFF") + "]\n";
            msg += "默认推送时间：" + format_time_label(time_cfg.push_hour, time_cfg.push_minute, time_cfg.update_hour, time_cfg.update_minute) + "\n";
            msg += "默认结算时间：" + format_time_label(time_cfg.eval_hour, time_cfg.eval_minute, time_cfg.update_hour, time_cfg.update_minute);
            rpc_client_.send_group_msg(event.group_id, msg);
            return true;
        } else if (sub_arg == "推送时间" || sub_arg.rfind("推送时间", 0) == 0) {
            std::string time_str;
            if (sub_arg.length() > std::string("推送时间").length()) {
                time_str = trim(sub_arg.substr(std::string("推送时间").length()));
            }
            if (time_str.empty()) {
                rpc_client_.send_group_msg(event.group_id, "𝐢 | 用法：/日推 推送时间 <HH:MM>");
                return true;
            }

            int new_h = 0, new_m = 0;
            if (!parse_time_hh_mm(time_str, new_h, new_m)) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 时间格式错误，请使用 HH:MM 格式 (如 09:00)");
                return true;
            }

            auto time_cfg = db_.get_daily_music_time_config();
            int new_push_offset = get_cycle_offset_minutes(new_h, new_m, time_cfg.update_hour, time_cfg.update_minute);
            int current_eval_offset = get_cycle_offset_minutes(time_cfg.eval_hour, time_cfg.eval_minute, time_cfg.update_hour, time_cfg.update_minute);

            if (current_eval_offset < new_push_offset) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 默认结算时间不可早于默认推送时间");
                return true;
            }

            db_.set_daily_push_time(new_h, new_m);
            if (daily_manager_) {
                daily_manager_->update_schedule_times(new_h, new_m, time_cfg.eval_hour, time_cfg.eval_minute);
            }
            std::string label = format_time_label(new_h, new_m, time_cfg.update_hour, time_cfg.update_minute);
            rpc_client_.send_group_msg(event.group_id, "➥ | 日推默认推送时间已更改至" + label);
            return true;
        } else if (sub_arg == "结算时间" || sub_arg.rfind("结算时间", 0) == 0) {
            std::string time_str;
            if (sub_arg.length() > std::string("结算时间").length()) {
                time_str = trim(sub_arg.substr(std::string("结算时间").length()));
            }
            if (time_str.empty()) {
                rpc_client_.send_group_msg(event.group_id, "𝐢 | 用法：/日推 结算时间 <HH:MM>");
                return true;
            }

            int new_h = 0, new_m = 0;
            if (!parse_time_hh_mm(time_str, new_h, new_m)) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 时间格式错误，请使用 HH:MM 格式 (如 23:40)");
                return true;
            }

            auto time_cfg = db_.get_daily_music_time_config();
            int current_push_offset = get_cycle_offset_minutes(time_cfg.push_hour, time_cfg.push_minute, time_cfg.update_hour, time_cfg.update_minute);
            int new_eval_offset = get_cycle_offset_minutes(new_h, new_m, time_cfg.update_hour, time_cfg.update_minute);

            if (new_eval_offset < current_push_offset) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 默认结算时间不可早于默认推送时间");
                return true;
            }

            db_.set_daily_eval_time(new_h, new_m);
            if (daily_manager_) {
                daily_manager_->update_schedule_times(time_cfg.push_hour, time_cfg.push_minute, new_h, new_m);
            }
            std::string label = format_time_label(new_h, new_m, time_cfg.update_hour, time_cfg.update_minute);
            rpc_client_.send_group_msg(event.group_id, "➥ | 日推默认结算时间已更改至" + label);
            return true;
        } else if (sub_arg == "更新时间" || sub_arg.rfind("更新时间", 0) == 0) {
            std::string time_str;
            if (sub_arg.length() > std::string("更新时间").length()) {
                time_str = trim(sub_arg.substr(std::string("更新时间").length()));
            }
            if (time_str.empty()) {
                rpc_client_.send_group_msg(event.group_id, "𝐢 | 用法：/日推 更新时间 <HH:MM>");
                return true;
            }

            int new_h = 0, new_m = 0;
            if (!parse_time_hh_mm(time_str, new_h, new_m)) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 时间格式错误，请使用 HH:MM 格式 (如 06:00)");
                return true;
            }

            db_.set_daily_update_time(new_h, new_m);
            char buf[16];
            std::snprintf(buf, sizeof(buf), "%02d:%02d", new_h, new_m);
            rpc_client_.send_group_msg(event.group_id, "➥ | 日推更新时间已更改至 " + std::string(buf));
            return true;
        } else if (sub_arg == "状态" || sub_arg == "status") {
            bool enabled = db_.is_daily_music_enabled(event.group_id);
            if (!enabled) {
                rpc_client_.send_group_msg(event.group_id, "𝐢 | 当前日推功能未开启");
                return true;
            }

            auto time_cfg = db_.get_daily_music_time_config();
            std::string today_str = DailyMusicManager::get_current_date_str(time_cfg.update_hour, time_cfg.update_minute);
            auto today_push = db_.get_today_daily_push(event.group_id, today_str);

            std::string msg = "❐ | 每日音乐推荐状态\n";
            msg += "今日音乐推荐：\n";

            if (today_push.has_value() && today_push->message_id > 0) {
                msg += "「" + today_push->item_name + "」- " + today_push->artist_name + "\n";
                auto [up, down] = today_push->evaluated ?
                    std::pair<int, int>{today_push->upvotes, today_push->downvotes} :
                    db_.get_daily_push_votes(today_push->message_id);
                int score = up - down;
                std::string score_str = (score >= 0 ? "+" : "") + std::to_string(score);
                msg += "反馈数据：[" + score_str + "]\n";

                if (today_push->evaluated) {
                    msg += "评价状态：<已结束评价>\n";
                } else {
                    char eval_buf[16];
                    std::snprintf(eval_buf, sizeof(eval_buf), "%02d:%02d", time_cfg.eval_hour, time_cfg.eval_minute);
                    msg += "评价状态：待 " + std::string(eval_buf) + " 结算\n";
                }

                std::time_t pushed_t = today_push->pushed_at;
                std::tm push_tm{};
#if defined(_WIN32)
                localtime_s(&push_tm, &pushed_t);
#else
                localtime_r(&pushed_t, &push_tm);
#endif
                char push_buf[16];
                std::snprintf(push_buf, sizeof(push_buf), "%02d:%02d", push_tm.tm_hour, push_tm.tm_min);
                msg += "推送时间：" + std::string(push_buf);
            } else {
                msg += "<今日暂未推送>\n";
                msg += "反馈数据：[+0]\n";
                char eval_buf[16];
                std::snprintf(eval_buf, sizeof(eval_buf), "%02d:%02d", time_cfg.eval_hour, time_cfg.eval_minute);
                msg += "评价状态：待 " + std::string(eval_buf) + " 结算\n";
                msg += "推送时间：<今日暂未推送>";
            }

            rpc_client_.send_group_msg(event.group_id, msg);
            return true;
        } else if (sub_arg == "结算" || sub_arg == "eval") {
            auto time_cfg = db_.get_daily_music_time_config();
            std::string today_str = DailyMusicManager::get_current_date_str(time_cfg.update_hour, time_cfg.update_minute);
            if (db_.is_daily_evaluated(event.group_id, today_str)) {
                rpc_client_.send_group_msg(event.group_id, "𝐢 | 当日日推评价已结算");
                return true;
            }
            daily_manager_->trigger_eval_now("", event.group_id);
            db_.set_daily_evaluated(event.group_id, today_str);
            rpc_client_.send_group_msg(event.group_id, "➥ | 已手动执行日推评价结算");
            return true;
        } else if (sub_arg == "重置" || sub_arg == "恢复" || sub_arg == "reset") {
            auto time_cfg = db_.get_daily_music_time_config();
            auto [now_h, now_m] = DailyMusicManager::get_current_time_hm();
            int now_offset = get_cycle_offset_minutes(now_h, now_m, time_cfg.update_hour, time_cfg.update_minute);
            int eval_offset = get_cycle_offset_minutes(time_cfg.eval_hour, time_cfg.eval_minute, time_cfg.update_hour, time_cfg.update_minute);

            if (now_offset >= eval_offset) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 已过日推默认结算时间，不可进行重置");
                return true;
            }

            std::string today_str = DailyMusicManager::get_current_date_str(time_cfg.update_hour, time_cfg.update_minute);
            db_.reset_daily_push_status(event.group_id, today_str);
            rpc_client_.send_group_msg(event.group_id, "➥ | 已重置日推功能");
            return true;
        } else {
            auto time_cfg = db_.get_daily_music_time_config();
            std::string today_str = DailyMusicManager::get_current_date_str(time_cfg.update_hour, time_cfg.update_minute);
            auto today_push = db_.get_today_daily_push(event.group_id, today_str);
            if (today_push.has_value() && (today_push->message_id > 0 || today_push->card_message_id > 0)) {
                // 后续触发：QQ群内对第一条日推信息（即转发卡片）进行引用（回复）
                int64_t reply_id = (today_push->message_id > 0) ? today_push->message_id : today_push->card_message_id;
                std::string reply_msg = "[CQ:reply,id=" + std::to_string(reply_id) + "]"
                                      + "今日音乐推荐为——\n「" + today_push->item_name + "」- " + today_push->artist_name;
                rpc_client_.send_group_msg(event.group_id, reply_msg);
                return true;
            }

            // 第一次触发：转发音乐卡片
            bool ok = daily_manager_->trigger_push_now("", event.group_id);
            if (!ok) {
                rpc_client_.send_group_msg(event.group_id, "✕ | 获取今日推荐失败，请检查网易云账号登录状态或网络");
            }
            return true;
        }
    }

    // 7. 指令：/群歌单 [群号] [音乐平台] <歌单名> (仅管理员)
    if (text == "/群歌单" || text == ".群歌单" ||
        text.rfind("/群歌单 ", 0) == 0 || text.rfind(".群歌单 ", 0) == 0 ||
        text.rfind("/群歌单\t", 0) == 0 || text.rfind(".群歌单\t", 0) == 0) {
        std::string prefix = (text[0] == '/') ? "/群歌单" : ".群歌单";
        std::string arg = trim(text.substr(prefix.length()));
        return handle_group_playlist_command(event.user_id, event.group_id, arg);
    }

    // 8. 指令：/添加音乐 <关键词> (普通群成员可用)
    if (text == "/添加音乐" || text == ".添加音乐" ||
        text.rfind("/添加音乐 ", 0) == 0 || text.rfind(".添加音乐 ", 0) == 0 ||
        text.rfind("/添加音乐\t", 0) == 0 || text.rfind(".添加音乐\t", 0) == 0) {
        auto pl_opt = db_.get_group_playlist(event.group_id);
        if (!pl_opt.has_value()) {
            rpc_client_.send_group_msg(event.group_id, "✕ | 当前群尚未设置群歌单，请管理员先使用 /群歌单 进行设置");
            return true;
        }

        std::string prefix = (text[0] == '/') ? "/添加音乐" : ".添加音乐";
        std::string keyword = trim(text.substr(prefix.length()));
        if (keyword.empty()) {
            rpc_client_.send_group_msg(event.group_id, "𝐢 | 用法：/添加音乐 <关键词>");
            return true;
        }

        // 检查是否有正在进行的交互选择
        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            auto it = pending_selections_.find(event.group_id);
            if (it != pending_selections_.end()) {
                if (std::chrono::steady_clock::now() <= it->second.expire_at) {
                    rpc_client_.send_group_msg(event.group_id, "𝐢 | 请先完成或回复「取消」当前操作");
                    return true;
                }
                pending_selections_.erase(it);
            }
        }

        auto acc_opt = db_.get_group_netease_account(event.group_id);
        std::string cookie = acc_opt.has_value() ? acc_opt->cookie : "";

        auto songs = netease_->search_songs(keyword, 5, cookie);
        if (songs.empty()) {
            rpc_client_.send_group_msg(event.group_id, "𝐢 | 未搜索到相关音乐，请更换关键词重试");
            return true;
        }

        std::vector<bot::protocol::ForwardNode> nodes;
        for (size_t i = 0; i < songs.size(); ++i) {
            const auto& s = songs[i];
            std::string content = s.name + "\n";
            if (!s.album_name.empty()) {
                content += s.artist_name + " - " + s.album_name;
            } else {
                content += s.artist_name;
            }
            if (!s.pic_url.empty()) {
                content += "\n[CQ:image,file=" + s.pic_url + "]";
            }

            bot::protocol::ForwardNode node;
            node.data.name = "候选音乐 #" + std::to_string(i + 1);
            node.data.uin = "2854196306";
            node.data.content = std::move(content);
            nodes.push_back(std::move(node));
        }

        rpc_client_.send_group_forward_msg(event.group_id, nodes);
        rpc_client_.send_group_msg(event.group_id,
            "❐ | 请回复序号选择要添加到「" + pl_opt->playlist_name + "」的音乐（支持多选，如 1 3 或 all），或回复「取消」中止操作");

        {
            std::lock_guard<std::mutex> lock(pending_mutex_);
            PendingSelection sel;
            sel.user_id = event.user_id;
            sel.target_group = event.group_id;
            sel.type = PendingType::AddSong;
            sel.platform = pl_opt->platform;
            sel.playlist_id = pl_opt->playlist_id;
            sel.playlist_name = pl_opt->playlist_name;
            sel.song_candidates = std::move(songs);
            sel.expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            pending_selections_[event.group_id] = std::move(sel);
        }
        return true;
    }

    return false;
}

bool MusicModule::handle_private_message(const bot::protocol::PrivateMessageEvent& event) {
    if (event.self_id > 0) {
        rpc_client_.set_self_id(event.self_id);
    }
    std::string text = trim(event.raw_message);
    if (text.empty()) return false;

    // 容错规范化：折叠用户误输入的重复前缀斜杠或点号 (如 //登录 -> /登录)
    while (text.size() > 1 && ((text[0] == '/' && text[1] == '/') || (text[0] == '.' && text[1] == '.'))) {
        text.erase(0, 1);
    }

    // 0. 优先检查并处理跨群共享账号的二次确认 (覆盖 / 取消)
    {
        std::lock_guard<std::mutex> lock(shares_mutex_);
        auto it = pending_shares_.find(event.user_id);
        if (it != pending_shares_.end()) {
            auto now = std::chrono::steady_clock::now();
            if (now > it->second.expire_at) {
                pending_shares_.erase(it);
            } else {
                auto conf = it->second;
                if (text == "覆盖" || text == "/覆盖" || text == ".覆盖") {
                    pending_shares_.erase(it);
                    auto src_acc = db_.get_group_netease_account(conf.src_group);
                    if (!src_acc.has_value() || src_acc->cookie.empty()) {
                        rpc_client_.send_private_msg(event.user_id, "✕ | 被共享群未登录网易云账号");
                        return true;
                    }

                    int slot = db_.allocate_account_slot(src_acc->account_uid, conf.dest_group, NeteasePlatformConfig::MAX_RECOMMEND_SLOTS);
                    if (slot < 0) {
                        rpc_client_.send_private_msg(event.user_id, "✕ | 共享该账号的群聊数量达到上限。");
                        return true;
                    }

                    // 清除 dest群 原账号的相关记录与今日日推记录，建立共享绑定并回复成功
                    db_.clear_group_netease_account(conf.dest_group);
                    std::string today_str = DailyMusicManager::get_current_date_str();
                    db_.reset_daily_push_status(conf.dest_group, today_str);
                    bool ok = db_.share_group_netease_account(conf.dest_group, conf.src_group, slot);
                    if (ok) {
                        rpc_client_.send_private_msg(event.user_id, "➥ | 账号共享成功！群 " + std::to_string(conf.dest_group) + " 已成功共享群 " + std::to_string(conf.src_group) + " 的网易云账号");
                    } else {
                        rpc_client_.send_private_msg(event.user_id, "✕ | 共享账号失败，请检查数据库状态");
                    }
                    return true;
                } else if (text == "取消" || text == "/取消" || text == ".取消" || text == "cancel" || text == "/cancel") {
                    pending_shares_.erase(it);
                    rpc_client_.send_private_msg(event.user_id, "➥ | 操作已取消");
                    return true;
                }
            }
        }
    }

    // 0.5 检查并处理 /单群模式 保留群号输入等待状态
    {
        bool has_pending_single = false;
        {
            std::lock_guard<std::mutex> lock(shares_mutex_);
            auto it = pending_single_modes_.find(event.user_id);
            if (it != pending_single_modes_.end()) {
                if (std::chrono::steady_clock::now() > it->second.expire_at) {
                    pending_single_modes_.erase(it);
                } else {
                    has_pending_single = true;
                }
            }
        }

        if (has_pending_single) {
            if (text == "取消" || text == "/取消" || text == ".取消" || text == "cancel" || text == "/cancel") {
                {
                    std::lock_guard<std::mutex> lock(shares_mutex_);
                    pending_single_modes_.erase(event.user_id);
                }
                rpc_client_.send_private_msg(event.user_id, "➥ | 已取消切换单群模式");
                return true;
            }
            if (!text.empty() && (text[0] == '/' || text[0] == '.')) {
                // 用户改发了其他指令，清除等待态并放行后续指令解析
                std::lock_guard<std::mutex> lock(shares_mutex_);
                pending_single_modes_.erase(event.user_id);
            } else {
                bool all_digits = !text.empty() && std::all_of(text.begin(), text.end(), [](unsigned char c) {
                    return std::isdigit(c) != 0;
                });
                int64_t target_group = 0;
                if (all_digits) {
                    try {
                        target_group = std::stoll(text);
                    } catch (...) {
                        target_group = 0;
                    }
                }
                if (!all_digits || target_group <= 10000) {
                    rpc_client_.send_private_msg(event.user_id, "✕ | QQ群号格式错误，请输入纯数字（或回复「取消」）");
                    return true;
                }
                if (!is_bot_in_group(target_group)) {
                    rpc_client_.send_private_msg(event.user_id, "✕ | 机器人未入群，无法将该群设为单群模式保留群（请重新输入群号或回复「取消」）");
                    return true;
                }

                {
                    std::lock_guard<std::mutex> lock(shares_mutex_);
                    pending_single_modes_.erase(event.user_id);
                }
                db_.set_single_group_id(target_group);
                db_.set_single_group_mode(true);
                rpc_client_.send_private_msg(event.user_id,
                    "➥ | 已切换至单群模式，仅保留群 " + std::to_string(target_group) + " 使用（私聊指令无需群号，已停用 /共享账号）");
                return true;
            }
        }
    }

    // 0.8 检查并处理私聊中的 /群歌单 重名歌单单选
    if (handle_private_playlist_selection(event.user_id, text)) {
        return true;
    }

    // 1. 取消正在进行的扫码登录
    if (text == "取消" || text == "/取消" || text == ".取消" || text == "cancel" || text == "/cancel") {
        if (qr_session_ && qr_session_->user_id == event.user_id) {
            cancel_qr_login_session();
            rpc_client_.send_private_msg(event.user_id, "➥ | 已取消扫码登录流程");
            return true;
        }
    }

    bool is_admin_cmd = (text == "/管理员" || text == ".管理员" || text == "/admin" || text == ".admin" ||
                         text.rfind("/管理员", 0) == 0 || text.rfind(".管理员", 0) == 0 ||
                         text.rfind("/admin", 0) == 0 || text.rfind(".admin", 0) == 0);
    bool is_single_mode_cmd = (text == "/单群模式" || text == ".单群模式");
    bool is_multi_mode_cmd = (text == "/多群模式" || text == ".多群模式");
    bool is_share_cmd = (text == "/共享账号" || text == ".共享账号" ||
                         text.rfind("/共享账号", 0) == 0 || text.rfind(".共享账号", 0) == 0);
    bool is_login_cmd = (text == "/登录" || text == ".登录" || text == "/login" || text == ".login" ||
                         text == "/网易云登录" || text == ".网易云登录" || text == "/扫码登录" || text == ".扫码登录" ||
                         text == "/cookie" || text == ".cookie" || text == "/设置cookie" || text == ".设置cookie" ||
                         text.rfind("/登录", 0) == 0 || text.rfind(".登录", 0) == 0 ||
                         text.rfind("/login", 0) == 0 || text.rfind(".login", 0) == 0 ||
                         text.rfind("/cookie", 0) == 0 || text.rfind(".cookie", 0) == 0 ||
                         text.rfind("/设置cookie", 0) == 0 || text.rfind(".设置cookie", 0) == 0);
    bool is_status_cmd = (text == "/账号状态" || text == ".账号状态" || text == "/登录状态" || text == ".登录状态" ||
                          text == "/status" || text == ".status" ||
                          text.rfind("/账号状态", 0) == 0 || text.rfind(".账号状态", 0) == 0 ||
                          text.rfind("/登录状态", 0) == 0 || text.rfind(".登录状态", 0) == 0 ||
                          text.rfind("/status", 0) == 0 || text.rfind(".status", 0) == 0);
    bool is_logout_cmd = (text == "/退出登录" || text == ".退出登录" || text == "/注销" || text == ".注销" ||
                          text == "/logout" || text == ".logout" ||
                          text.rfind("/退出登录", 0) == 0 || text.rfind(".退出登录", 0) == 0 ||
                          text.rfind("/注销", 0) == 0 || text.rfind(".注销", 0) == 0 ||
                          text.rfind("/logout", 0) == 0 || text.rfind(".logout", 0) == 0);
    bool is_playlist_cmd = (text == "/群歌单" || text == ".群歌单" ||
                            text.rfind("/群歌单 ", 0) == 0 || text.rfind(".群歌单 ", 0) == 0 ||
                            text.rfind("/群歌单\t", 0) == 0 || text.rfind(".群歌单\t", 0) == 0);

    // 若不是本模块支持的私聊指令，直接放行
    if (!is_admin_cmd && !is_single_mode_cmd && !is_multi_mode_cmd && !is_share_cmd && !is_login_cmd && !is_status_cmd && !is_logout_cmd && !is_playlist_cmd) {
        return false;
    }

    if (is_playlist_cmd) {
        std::string prefix = (text[0] == '/') ? "/群歌单" : ".群歌单";
        std::string arg = trim(text.substr(prefix.length()));
        return handle_group_playlist_command(event.user_id, 0, arg);
    }

    // 2. 超级管理员首登机制：若当前数据库无任何管理员，首位发送 /登录 或 /管理员 的私聊用户静默成为初始超级管理员
    bool has_admins = db_.has_any_admin();
    if (!has_admins && (is_admin_cmd || is_single_mode_cmd || is_multi_mode_cmd || is_login_cmd || is_share_cmd)) {
        db_.add_admin(event.user_id);
    }

    bool is_admin = db_.is_admin(event.user_id);
    bool single_mode = db_.is_single_group_mode();

    // 2.5 模式切换命令：/单群模式 与 /多群模式 (仅管理员在私聊触发)
    if (is_single_mode_cmd) {
        if (!is_admin) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 权限不足");
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(shares_mutex_);
            pending_single_modes_[event.user_id] = PendingSingleModeConfirm{
                .expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60)
            };
        }
        rpc_client_.send_private_msg(event.user_id, "𝐢 | 请输入要保留使用的 QQ 群号（回复「取消」可中止）");
        return true;
    }

    if (is_multi_mode_cmd) {
        if (!is_admin) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 权限不足");
            return true;
        }
        {
            std::lock_guard<std::mutex> lock(shares_mutex_);
            pending_single_modes_.erase(event.user_id);
        }
        if (!single_mode) {
            rpc_client_.send_private_msg(event.user_id, "𝐢 | 当前已处于多群模式");
            return true;
        }
        db_.set_single_group_mode(false);
        rpc_client_.send_private_msg(event.user_id,
            "➥ | 已切换至多群模式（分群绑定账号，私聊指令需指定群号，已启用 /共享账号）");
        return true;
    }

    // 3. 管理员命令：/管理员 或 /admin
    if (is_admin_cmd) {
        if (!is_admin) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 权限不足");
            return true;
        }

        std::string sub_arg;
        if (text.rfind("/管理员", 0) == 0 || text.rfind(".管理员", 0) == 0) {
            sub_arg = trim(text.substr(std::string("/管理员").length()));
        } else if (text.rfind("/admin", 0) == 0 || text.rfind(".admin", 0) == 0) {
            sub_arg = trim(text.substr(std::string("/admin").length()));
        }

        if (sub_arg == "列表" || sub_arg == "list") {
            auto admins = db_.get_admins();
            std::string msg = "┏管理员列表 (共 " + std::to_string(admins.size()) + " 人)━\n";
            for (size_t i = 0; i < admins.size(); ++i) {
                msg += "┃• " + std::to_string(admins[i]);
                if (i + 1 < admins.size()) msg += "\n";
            }
            rpc_client_.send_private_msg(event.user_id, msg);
            return true;
        }

        auto space_pos = sub_arg.find_first_of(" \t");
        std::string action = (space_pos == std::string::npos) ? sub_arg : sub_arg.substr(0, space_pos);
        std::string target_str = (space_pos == std::string::npos) ? "" : trim(sub_arg.substr(space_pos + 1));

        if (action == "添加" || action == "add") {
            if (target_str.empty()) {
                rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/管理员 添加 <QQ号>");
                return true;
            }
            try {
                int64_t target_qq = std::stoll(target_str);
                if (target_qq <= 10000) {
                    rpc_client_.send_private_msg(event.user_id, "✕ | QQ号不合法");
                    return true;
                }
                if (db_.is_admin(target_qq)) {
                    rpc_client_.send_private_msg(event.user_id, "➥ | 管理员列表已存在 " + std::to_string(target_qq));
                    return true;
                }
                if (db_.add_admin(target_qq)) {
                    rpc_client_.send_private_msg(event.user_id, "➥ | 管理员新增 " + std::to_string(target_qq));
                } else {
                    rpc_client_.send_private_msg(event.user_id, "✕ | 添加管理员失败，请检查数据库");
                }
            } catch (...) {
                rpc_client_.send_private_msg(event.user_id, "✕ | QQ号格式错误，请输入纯数字");
            }
            return true;
        } else if (action == "删除" || action == "移除" || action == "del" || action == "remove") {
            if (target_str.empty()) {
                rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/管理员 删除 <QQ号>");
                return true;
            }
            try {
                int64_t target_qq = std::stoll(target_str);
                if (MusicDatabase::is_hardcoded_admin(target_qq)) {
                    rpc_client_.send_private_msg(event.user_id, "➥ | 不可移除管理员 " + std::to_string(target_qq));
                    return true;
                }
                if (!db_.is_admin(target_qq)) {
                    rpc_client_.send_private_msg(event.user_id, "✕ | QQ号 " + std::to_string(target_qq) + " 不在管理员列表中");
                    return true;
                }
                if (db_.remove_admin(target_qq)) {
                    rpc_client_.send_private_msg(event.user_id, "➥ | 管理员移除 " + std::to_string(target_qq));
                } else {
                    rpc_client_.send_private_msg(event.user_id, "✕ | 移除管理员失败，请检查数据库");
                }
            } catch (...) {
                rpc_client_.send_private_msg(event.user_id, "✕ | QQ号格式错误，请输入纯数字");
            }
            return true;
        } else {
            int64_t bound_gid = db_.get_single_group_id();
            std::string mode_desc;
            if (single_mode) {
                mode_desc = bound_gid > 0 ? ("单群模式，保留群 " + std::to_string(bound_gid)) : "单群模式，未绑定群号";
            } else {
                mode_desc = "多群模式";
            }
            std::string help = "┏管理员指令帮助（当前：" + mode_desc + "）━\n";
            help += "┃• /单群模式 / /多群模式 - 切换运行模式\n";
            help += "┃• /管理员 列表 - 查看管理员名单\n";
            help += "┃• /管理员 添加 <QQ> - 添加管理员\n";
            help += "┃• /管理员 删除 <QQ> - 移除管理员\n";
            if (single_mode) {
                help += "┃• /登录 - 扫码登录保留群网易云账号\n";
                help += "┃• /登录 <Cookie> - 导入保留群Cookie凭据\n";
                help += "┃• /账号状态 - 查看网易云登录态\n";
                help += "┃• /退出登录 - 退出网易云登录\n";
                help += "┃• /群歌单 [平台] <歌单名> - 设置群歌单";
            } else {
                help += "┃• /登录 <QQ群号> - 扫码为指定群登录网易云\n";
                help += "┃• /登录 <QQ群号> <Cookie> - 导入Cookie凭据\n";
                help += "┃• /账号状态 <QQ群号> - 查看群网易云登录态\n";
                help += "┃• /退出登录 <QQ群号> - 退出群网易云登录\n";
                help += "┃• /共享账号 <dest群> <src群> - 跨群共享账号\n";
                help += "┃• /群歌单 <QQ群号> [平台] <歌单名> - 设置群歌单";
            }
            rpc_client_.send_private_msg(event.user_id, help);
            return true;
        }
    }

    // 4. 共享账号命令：/共享账号 <dest群号> <src群号> (仅多群模式可用)
    if (is_share_cmd) {
        if (single_mode) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 当前为单群模式，已停用 /共享账号 指令（如需使用请先发送 /多群模式 切换）");
            return true;
        }
        if (!is_admin) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 权限不足：仅限管理员配置账号共享");
            return true;
        }

        std::string sub_arg;
        if (text.rfind("/共享账号", 0) == 0) sub_arg = trim(text.substr(std::string("/共享账号").length()));
        else if (text.rfind(".共享账号", 0) == 0) sub_arg = trim(text.substr(std::string(".共享账号").length()));

        std::istringstream iss(sub_arg);
        std::string dest_str, src_str;
        iss >> dest_str >> src_str;

        if (dest_str.empty() || src_str.empty()) {
            rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/共享账号 <dest群号> <src群号>");
            return true;
        }

        int64_t dest_group = 0, src_group = 0;
        try {
            dest_group = std::stoll(dest_str);
            src_group = std::stoll(src_str);
        } catch (...) {
            rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/共享账号 <dest群号> <src群号>");
            return true;
        }

        if (dest_group <= 10000 || src_group <= 10000) {
            rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/共享账号 <dest群号> <src群号>");
            return true;
        }

        if (dest_group == src_group) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 目标群与源群不能相同");
            return true;
        }

        // 机器人先判断自己是否在目标群里
        if (!is_bot_in_group(dest_group)) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 机器人未入群不可为该群添加网易云账号");
            return true;
        }

        // 检查源群是否已登录网易云账号
        auto src_acc = db_.get_group_netease_account(src_group);
        if (!src_acc.has_value() || src_acc->cookie.empty()) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 被共享群未登录网易云账号");
            return true;
        }

        // 在共享群发起共享前进行拦截检查上限
        int slot = db_.allocate_account_slot(src_acc->account_uid, dest_group, NeteasePlatformConfig::MAX_RECOMMEND_SLOTS);
        if (slot < 0) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 共享该账号的群聊数量达到上限。");
            return true;
        }

        // 检查 dest群 是否已有账号绑定
        auto dest_acc = db_.get_group_netease_account(dest_group);
        if (dest_acc.has_value() && !dest_acc->cookie.empty()) {
            std::lock_guard<std::mutex> lock(shares_mutex_);
            PendingShareConfirm conf;
            conf.user_id = event.user_id;
            conf.dest_group = dest_group;
            conf.src_group = src_group;
            conf.expire_at = std::chrono::steady_clock::now() + std::chrono::seconds(60);
            pending_shares_[event.user_id] = conf;

            std::string prompt = "❐ | 目标群当前已绑定网易云账号\n"
                                 "是否覆盖现有账号绑定？\n"
                                 "➫ 请回复「覆盖」或「取消」";
            rpc_client_.send_private_msg(event.user_id, prompt);
            return true;
        }

        // dest群 原本没有账号，直接建立共享绑定
        bool ok = db_.share_group_netease_account(dest_group, src_group, slot);
        if (ok) {
            rpc_client_.send_private_msg(event.user_id, "➥ | 账号共享成功！群 " + std::to_string(dest_group) + " 已成功共享群 " + std::to_string(src_group) + " 的网易云账号");
        } else {
            rpc_client_.send_private_msg(event.user_id, "✕ | 共享账号失败，请检查数据库状态");
        }
        return true;
    }

    // 5. 扫码登录或直接导入 Cookie 命令：
    //    - 单群模式：/登录 [Cookie]
    //    - 多群模式：/登录 <QQ群号> [Cookie]
    if (is_login_cmd) {
        if (!is_admin) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 权限不足：仅限管理员登录网易云音乐账号，如需授权请联系管理员");
            return true;
        }

        std::string full_arg;
        const std::vector<std::string> prefixes = {
            "/设置cookie", ".设置cookie", "/网易云登录", ".网易云登录", "/扫码登录", ".扫码登录",
            "/cookie", ".cookie", "/登录", ".登录", "/login", ".login"
        };
        for (const auto& prefix : prefixes) {
            if (text.rfind(prefix, 0) == 0) {
                full_arg = trim(text.substr(prefix.size()));
                break;
            }
        }

        int64_t target_group = 0;
        std::string cookie_arg;

        if (single_mode) {
            target_group = db_.get_single_group_id();
            if (target_group <= 0) {
                rpc_client_.send_private_msg(event.user_id, "✕ | 当前处于单群模式但尚未绑定保留群号，请先发送 /单群模式 设置群号");
                return true;
            }
            // 单群模式：无需提供群号，参数直接作为可选 Cookie
            cookie_arg = full_arg;
        } else {
            if (full_arg.empty()) {
                rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/登录 <QQ群号> [Cookie]");
                return true;
            }

            std::istringstream iss(full_arg);
            std::string group_str;
            iss >> group_str;

            try {
                target_group = std::stoll(group_str);
            } catch (...) {
                rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/登录 <QQ群号> [Cookie]");
                return true;
            }

            if (target_group <= 10000) {
                rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/登录 <QQ群号> [Cookie]");
                return true;
            }

            // 机器人先判断自己是否在这个群里
            if (!is_bot_in_group(target_group)) {
                rpc_client_.send_private_msg(event.user_id, "✕ | 机器人未入群不可为该群添加网易云账号");
                return true;
            }

            cookie_arg = trim(full_arg.substr(group_str.size()));
        }

        if (!cookie_arg.empty()) {
            if (cookie_arg.find("MUSIC_U") != std::string::npos) {
                std::string clean_cookie;
                auto u_pos = cookie_arg.find("MUSIC_U=");
                if (u_pos != std::string::npos) {
                    size_t v_start = u_pos + 8;
                    size_t v_end = v_start;
                    while (v_end < cookie_arg.size() && (std::isalnum(static_cast<unsigned char>(cookie_arg[v_end])) ||
                                                  cookie_arg[v_end] == '_' || cookie_arg[v_end] == '-' ||
                                                  cookie_arg[v_end] == '%' || cookie_arg[v_end] == '.')) {
                        v_end++;
                    }
                    clean_cookie = "MUSIC_U=" + cookie_arg.substr(v_start, v_end - v_start);
                } else {
                    clean_cookie = cookie_arg;
                }

                auto csrf_pos = cookie_arg.find("__csrf=");
                if (csrf_pos != std::string::npos) {
                    size_t c_start = csrf_pos + 7;
                    size_t c_end = c_start;
                    while (c_end < cookie_arg.size() && (std::isalnum(static_cast<unsigned char>(cookie_arg[c_end])) ||
                                                  cookie_arg[c_end] == '_' || cookie_arg[c_end] == '-')) {
                        c_end++;
                    }
                    std::string csrf_val = cookie_arg.substr(c_start, c_end - c_start);
                    if (!csrf_val.empty()) {
                        clean_cookie += "; __csrf=" + csrf_val;
                    }
                }

                cancel_qr_login_session();

                auto status = netease_->check_login_status(clean_cookie);
                if (status.is_logged_in) {
                    int slot = db_.allocate_account_slot(status.user_id, target_group, NeteasePlatformConfig::MAX_RECOMMEND_SLOTS);
                    if (slot < 0) {
                        db_.clear_group_netease_account(target_group);
                        rpc_client_.send_private_msg(event.user_id, "✕ | 共享该账号的群聊数量达到上限。");
                        return true;
                    }

                    db_.set_group_netease_account(target_group, clean_cookie, status.nickname, status.user_id, status.is_vip, slot);
                    netease_->set_cookie(clean_cookie);
                    db_.set_config("netease_cookie", clean_cookie);

                    std::string vip_str = status.is_vip ? "VIP用户" : "普通用户";
                    std::string msg = "登录成功！\n";
                    msg += "方式：Cookie导入\n";
                    msg += "当前账号：" + status.nickname + "（UID：" + std::to_string(status.user_id) + "）\n";
                    msg += vip_str;
                    rpc_client_.send_private_msg(event.user_id, msg);
                    std::cout << "[MusicModule] Admin UID " << event.user_id << " imported valid NetEase cookie for group "
                              << target_group
                              << " (User: " << status.nickname << ", UID: " << status.user_id << ", VIP: " << (status.is_vip ? "YES" : "NO") << ")." << std::endl;
                } else {
                    std::string msg = "登录失败！\n";
                    msg += "原因：该 Cookie 凭据未通过网易云服务器鉴权 (account: null)\n";
                    msg += "➫ 请在电脑网页访问 music.163.com 确认正常登录后，按 F12 复制最新的 MUSIC_U";
                    rpc_client_.send_private_msg(event.user_id, msg);
                    std::cout << "[MusicModule] Admin UID " << event.user_id << " imported cookie but verification returned unauthenticated." << std::endl;
                }
                return true;
            } else {
                std::string msg = "登录失败！\n";
                msg += "原因：未检测到核心凭据 MUSIC_U\n";
                msg += "➫ 请确保内容包含类似「MUSIC_U=...」字段";
                rpc_client_.send_private_msg(event.user_id, msg);
                return true;
            }
        }

        start_qr_login_session(event.user_id, target_group);
        return true;
    }

    // 6. 账号状态查询命令：
    //    - 单群模式：/账号状态
    //    - 多群模式：/账号状态 <QQ群号>
    if (is_status_cmd) {
        std::optional<GroupNeteaseAccount> acc_opt;
        if (single_mode) {
            int64_t target_group = db_.get_single_group_id();
            if (target_group <= 0) {
                rpc_client_.send_private_msg(event.user_id, "✕ | 当前处于单群模式但尚未绑定保留群号，请先发送 /单群模式 设置群号");
                return true;
            }
            acc_opt = db_.get_group_netease_account(target_group);
        } else {
            std::string sub_arg;
            const std::vector<std::string> prefixes = {
                "/账号状态", ".账号状态", "/登录状态", ".登录状态", "/status", ".status"
            };
            for (const auto& prefix : prefixes) {
                if (text.rfind(prefix, 0) == 0) {
                    sub_arg = trim(text.substr(prefix.size()));
                    break;
                }
            }

            if (sub_arg.empty()) {
                rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/账号状态 <QQ群号>");
                return true;
            }

            int64_t target_group = 0;
            try {
                target_group = std::stoll(sub_arg);
            } catch (...) {
                rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/账号状态 <QQ群号>");
                return true;
            }

            if (target_group <= 10000) {
                rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/账号状态 <QQ群号>");
                return true;
            }

            if (!is_bot_in_group(target_group)) {
                rpc_client_.send_private_msg(event.user_id, "✕ | 机器人未入群不可为该群添加网易云账号");
                return true;
            }

            acc_opt = db_.get_group_netease_account(target_group);
        }

        std::string cookie = acc_opt.has_value() ? acc_opt->cookie : "";
        if (cookie.empty() || cookie.find("MUSIC_U") == std::string::npos) {
            rpc_client_.send_private_msg(event.user_id, "登录态：未登录\n➫ 请管理员私聊机器人登录账号进行授权");
            return true;
        }

        auto status = netease_->check_login_status(cookie);
        if (status.is_logged_in) {
            std::string vip_str = status.is_vip ? "VIP用户" : "普通用户";
            std::string msg = "登录态：已登录\n";
            msg += "当前账号：" + status.nickname + "（UID：" + std::to_string(status.user_id) + "）\n";
            msg += vip_str;
            rpc_client_.send_private_msg(event.user_id, msg);
        } else {
            rpc_client_.send_private_msg(event.user_id, "登录态：未登录\n➫ 请管理员私聊机器人登录账号进行授权");
        }
        return true;
    }

    // 7. 退出登录命令：
    //    - 单群模式：/退出登录
    //    - 多群模式：/退出登录 <QQ群号>
    if (is_logout_cmd) {
        if (!is_admin) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 权限不足：仅限管理员执行该操作");
            return true;
        }

        if (single_mode) {
            int64_t target_group = db_.get_single_group_id();
            if (target_group <= 0) {
                rpc_client_.send_private_msg(event.user_id, "✕ | 当前处于单群模式但尚未绑定保留群号，请先发送 /单群模式 设置群号");
                return true;
            }
            db_.clear_group_netease_account(target_group);
            db_.set_config("netease_cookie", "");
            netease_->set_cookie("");
            rpc_client_.send_private_msg(event.user_id, "➥ | 已清除网易云账号登录凭据并退出登录");
            return true;
        }

        std::string sub_arg;
        const std::vector<std::string> prefixes = {
            "/退出登录", ".退出登录", "/注销", ".注销", "/logout", ".logout"
        };
        for (const auto& prefix : prefixes) {
            if (text.rfind(prefix, 0) == 0) {
                sub_arg = trim(text.substr(prefix.size()));
                break;
            }
        }

        if (sub_arg.empty()) {
            rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/退出登录 <QQ群号>");
            return true;
        }

        int64_t target_group = 0;
        try {
            target_group = std::stoll(sub_arg);
        } catch (...) {
            rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/退出登录 <QQ群号>");
            return true;
        }

        if (target_group <= 10000) {
            rpc_client_.send_private_msg(event.user_id, "𝐢 | 用法：/退出登录 <QQ群号>");
            return true;
        }

        if (!is_bot_in_group(target_group)) {
            rpc_client_.send_private_msg(event.user_id, "✕ | 机器人未入群不可为该群添加网易云账号");
            return true;
        }

        db_.clear_group_netease_account(target_group);
        rpc_client_.send_private_msg(event.user_id, "➥ | 已清除网易云账号登录凭据并退出登录");
        return true;
    }

    return false;
}

void MusicModule::start_qr_login_session(int64_t user_id, int64_t target_group) {
    cancel_qr_login_session();

    auto key_res = netease_->get_qr_key();
    if (!key_res.success || key_res.unikey.empty()) {
        std::string err = key_res.error.empty() ? "网络请求超时或接口异常，请稍后重试" : key_res.error;
        rpc_client_.send_private_msg(user_id, "✕ | 获取登录二维码失败：" + err);
        return;
    }

    qr_session_ = std::make_unique<QrLoginSession>();
    qr_session_->user_id = user_id;
    qr_session_->target_group = target_group;
    qr_session_->unikey = key_res.unikey;
    qr_session_->poll_count = 0;
    qr_session_->prompted_confirm = false;
    qr_session_->png_path = "/tmp/netease_qr_" + std::to_string(user_id) + ".png";
    qr_session_->timer = std::make_unique<boost::asio::steady_timer>(ioc_);

    std::string base64_img = NeteaseClient::generate_qr_image_base64(key_res.url, qr_session_->png_path);

    std::string msg = "❐ | 网易云音乐扫码登录\n";
    msg += "请使用网易云音乐 APP 扫描下方二维码确认登录\n";
    msg += "（有效时间约 5 分钟，如未显示二维码请复制下方链接在手机打开）\n";
    if (!base64_img.empty()) {
        msg += "[CQ:image,file=base64://" + base64_img + "]\n";
    }
    msg += key_res.url + "\n";
    msg += "𝐢 | 发送「取消」可终止登录";

    rpc_client_.send_private_msg(user_id, msg);
    schedule_qr_poll();
}

void MusicModule::schedule_qr_poll() {
    if (!qr_session_ || !qr_session_->timer) return;

    qr_session_->timer->expires_after(std::chrono::seconds(2));
    qr_session_->timer->async_wait([this](const boost::system::error_code& ec) {
        on_qr_poll_timer(ec);
    });
}

void MusicModule::on_qr_poll_timer(const boost::system::error_code& ec) {
    if (ec || !qr_session_) return;

    qr_session_->poll_count++;
    if (qr_session_->poll_count > 150) {
        int64_t uid = qr_session_->user_id;
        cancel_qr_login_session();
        rpc_client_.send_private_msg(uid, "✕ | 二维码已超时失效，请重新发送 /登录");
        return;
    }

    auto check_res = netease_->check_qr_login(qr_session_->unikey);
    if (check_res.code == 803) {
        int64_t uid = qr_session_->user_id;
        int64_t target_group = qr_session_->target_group;
        std::string cookie = check_res.cookie;
        if (cookie.empty()) {
            cookie = netease_->get_cookie();
        }
        if (!cookie.empty()) {
            netease_->set_cookie(cookie);
            db_.set_config("netease_cookie", cookie);
        }
        cancel_qr_login_session();

        auto status = netease_->check_login_status(cookie);
        std::string nick = (status.is_logged_in && !status.nickname.empty()) ? status.nickname : (!check_res.nickname.empty() ? check_res.nickname : qr_session_->nickname);
        int64_t acc_uid = (status.is_logged_in && status.user_id > 0) ? status.user_id : 0;
        std::string uid_str = acc_uid > 0 ? std::to_string(acc_uid) : std::to_string(uid);
        std::string vip_str = status.is_vip ? "VIP用户" : "普通用户";

        if (!cookie.empty() && target_group > 0) {
            int slot = db_.allocate_account_slot(acc_uid, target_group, NeteasePlatformConfig::MAX_RECOMMEND_SLOTS);
            if (slot < 0) {
                db_.clear_group_netease_account(target_group);
                rpc_client_.send_private_msg(uid, "✕ | 共享该账号的群聊数量达到上限。");
                return;
            }
            db_.set_group_netease_account(target_group, cookie, nick, acc_uid, status.is_vip, slot);
        }

        std::string success_msg = "登录成功！\n";
        success_msg += "方式：扫码登录\n";
        success_msg += "当前账号：" + nick + "（UID：" + uid_str + "）\n";
        success_msg += vip_str;
        rpc_client_.send_private_msg(uid, success_msg);

        std::cout << "[MusicModule] QR login successfully finalized for UID: " << uid
                  << ", target_group: " << target_group
                  << ", cookie length: " << cookie.size()
                  << ", has_MUSIC_U=" << (cookie.find("MUSIC_U") != std::string::npos ? "YES" : "NO")
                  << std::endl;
        return;
    } else if (check_res.code == 802) {
        if (!check_res.nickname.empty()) {
            qr_session_->nickname = check_res.nickname;
        }
        if (!check_res.avatar_url.empty()) {
            qr_session_->avatar_url = check_res.avatar_url;
        }
        // 扫码成功静默处理，不向私聊发送任何消息，直接继续轮询等待手机端确认
        schedule_qr_poll();
    } else if (check_res.code == 801) {
        schedule_qr_poll();
    } else if (check_res.code == 800) {
        int64_t uid = qr_session_->user_id;
        cancel_qr_login_session();
        rpc_client_.send_private_msg(uid, "✕ | 二维码已过期，登录已终止。如需登录请重新发送 /登录");
        return;
    } else if (check_res.code == 8821) {
        int64_t uid = qr_session_->user_id;
        cancel_qr_login_session();
        std::string warn_msg = "✕ | 网易云登录受阻：触发官方安全风控（错误码 8821：请切换其他登录方式或升级新版本再试）。\n";
        warn_msg += "💡 官方风控已限制当前网络环境下的扫码授权，推荐采用 Cookie 导入方式：\n";
        warn_msg += "1. 在浏览器打开并登录网易云官网 music.163.com\n";
        warn_msg += "2. 按 F12 打开开发者工具，在 Application -> Cookies 中复制 MUSIC_U\n";
        warn_msg += "3. 私聊发送：/登录 MUSIC_U=你的凭据内容";
        rpc_client_.send_private_msg(uid, warn_msg);
        return;
    } else {
        if (check_res.code != 801 && check_res.code != 802) {
            int64_t uid = qr_session_->user_id;
            cancel_qr_login_session();
            rpc_client_.send_private_msg(uid, "✕ | 扫码登录异常（错误码 " + std::to_string(check_res.code) + "：" + check_res.message + "），登录已终止。\n💡 建议使用 Cookie 导入方式：私聊发送 /登录 MUSIC_U=你的凭据");
            return;
        }
        schedule_qr_poll();
    }
}

void MusicModule::cancel_qr_login_session() {
    if (!qr_session_) return;
    boost::system::error_code ec;
    if (qr_session_->timer) {
        qr_session_->timer->cancel(ec);
    }
    if (!qr_session_->png_path.empty()) {
        std::filesystem::remove(qr_session_->png_path, ec);
    }
    qr_session_.reset();
}

} // namespace bot::module::music
