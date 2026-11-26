#include <mqtt/async_client.h>
#include <mqtt/ssl_options.h>
#include <mqtt/will_options.h>

#include <pqxx/pqxx>

#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

const std::string SERVER_ADDRESS = "ssl://gruppe7.vps.webdock.cloud:8883";
const std::string CLIENT_ID = "questdb-subscriber-01";
const std::string GROUP_ID = "Group7";
const std::string EDGE_NODE_ID = "thingy91x-01";
const std::string EDGE_TOPIC_FILTER =
    "spBv1.0/" + GROUP_ID + "/+/" + EDGE_NODE_ID;
const std::string NODE_COMMAND_TOPIC =
    "spBv1.0/" + GROUP_ID + "/NCMD/" + EDGE_NODE_ID;
const std::string STATE_TOPIC = "spBv1.0/STATE/" + CLIENT_ID;
const std::string DEVICE_LOG_TOPIC = EDGE_NODE_ID + "/logs";
const std::string SPARKPLUG_PREFIX = "spBv1.0/" + GROUP_ID + "/";
const std::string THINGY_BIRTH_TOPIC = SPARKPLUG_PREFIX + "NBIRTH/" + EDGE_NODE_ID;
const std::string THINGY_DATA_TOPIC = SPARKPLUG_PREFIX + "NDATA/" + EDGE_NODE_ID;
const std::string THINGY_DEATH_TOPIC = SPARKPLUG_PREFIX + "NDEATH/" + EDGE_NODE_ID;
constexpr std::string_view ESP32_GAS = "esp32-01";
constexpr std::string_view ESP32_DHT = "esp32-02";
constexpr int NODE_COMMAND_QOS = 0;

class ProtoReader {
public:
    explicit ProtoReader(std::string_view bytes) : bytes_(bytes) {}

    bool empty() const { return position_ == bytes_.size(); }

    bool read_varint(std::uint64_t& value)
    {
        value = 0;
        for (unsigned shift = 0; shift < 70; shift += 7) {
            if (position_ >= bytes_.size()) {
                return false;
            }

            const auto byte = static_cast<std::uint8_t>(bytes_[position_++]);
            if (shift == 63 && (byte & 0xfeU) != 0) {
                return false;
            }
            value |= static_cast<std::uint64_t>(byte & 0x7fU) << shift;
            if ((byte & 0x80U) == 0) {
                return true;
            }
        }
        return false;
    }

    bool read_key(std::uint32_t& field, std::uint8_t& wire_type)
    {
        std::uint64_t key;
        if (!read_varint(key) || key == 0 || (key >> 3) > 0x1fffffffU) {
            return false;
        }
        field = static_cast<std::uint32_t>(key >> 3);
        wire_type = static_cast<std::uint8_t>(key & 0x07U);
        return wire_type == 0 || wire_type == 1 || wire_type == 2 || wire_type == 5;
    }

    bool read_bytes(std::string_view& value)
    {
        std::uint64_t length;
        if (!read_varint(length) || length > bytes_.size() - position_) {
            return false;
        }
        value = bytes_.substr(position_, static_cast<std::size_t>(length));
        position_ += static_cast<std::size_t>(length);
        return true;
    }

    bool read_fixed32(std::uint32_t& value)
    {
        if (bytes_.size() - position_ < sizeof(value)) {
            return false;
        }
        value = 0;
        for (unsigned i = 0; i < sizeof(value); ++i) {
            value |= static_cast<std::uint32_t>(
                         static_cast<std::uint8_t>(bytes_[position_++]))
                     << (i * 8);
        }
        return true;
    }

    bool read_fixed64(std::uint64_t& value)
    {
        if (bytes_.size() - position_ < sizeof(value)) {
            return false;
        }
        value = 0;
        for (unsigned i = 0; i < sizeof(value); ++i) {
            value |= static_cast<std::uint64_t>(
                         static_cast<std::uint8_t>(bytes_[position_++]))
                     << (i * 8);
        }
        return true;
    }

    bool skip(std::uint8_t wire_type)
    {
        std::uint64_t ignored;
        std::string_view bytes;
        switch (wire_type) {
        case 0:
            return read_varint(ignored);
        case 1:
            if (bytes_.size() - position_ < 8) return false;
            position_ += 8;
            return true;
        case 2:
            return read_bytes(bytes);
        case 5:
            if (bytes_.size() - position_ < 4) return false;
            position_ += 4;
            return true;
        default:
            return false;
        }
    }

private:
    std::string_view bytes_;
    std::size_t position_ = 0;
};

struct SparkplugMetric {
    std::string name;
    std::optional<std::uint64_t> alias;
    std::optional<std::uint64_t> timestamp_ms;
    std::optional<double> value;
    bool is_historical = false;
    bool is_null = false;
};

struct SparkplugPayload {
    std::vector<SparkplugMetric> metrics;
    std::optional<std::uint64_t> sequence;
    std::optional<std::uint64_t> timestamp_ms;
};

bool parse_metric(std::string_view bytes, SparkplugMetric& metric)
{
    ProtoReader reader(bytes);
    while (!reader.empty()) {
        std::uint32_t field;
        std::uint8_t wire;
        if (!reader.read_key(field, wire)) return false;

        if (field == 1 && wire == 2) {
            std::string_view name;
            if (!reader.read_bytes(name)) return false;
            metric.name.assign(name.data(), name.size());
        } else if ((field == 2 || field == 3 || field == 5 || field == 10 || field == 11 || field == 7) && wire == 0) {
            std::uint64_t value;
            if (!reader.read_varint(value)) return false;
            if (field == 2) metric.alias = value;
            if (field == 3) metric.timestamp_ms = value;
            if (field == 5) metric.is_historical = value != 0;
            if (field == 7) metric.is_null = value != 0;
            if (field == 10 || field == 11) metric.value = static_cast<double>(value);
        } else if (field == 12 && wire == 5) {
            std::uint32_t bits;
            if (!reader.read_fixed32(bits)) return false;
            float value;
            std::memcpy(&value, &bits, sizeof(value));
            metric.value = static_cast<double>(value);
        } else if (field == 13 && wire == 1) {
            std::uint64_t bits;
            if (!reader.read_fixed64(bits)) return false;
            double value;
            std::memcpy(&value, &bits, sizeof(value));
            metric.value = value;
        } else if (!reader.skip(wire)) {
            return false;
        }
    }
    return true;
}

bool parse_payload(std::string_view bytes, SparkplugPayload& payload)
{
    ProtoReader reader(bytes);
    while (!reader.empty()) {
        std::uint32_t field;
        std::uint8_t wire;
        if (!reader.read_key(field, wire)) return false;

        if (field == 1 && wire == 0) {
            std::uint64_t timestamp_ms;
            if (!reader.read_varint(timestamp_ms)) return false;
            payload.timestamp_ms = timestamp_ms;
        } else if (field == 2 && wire == 2) {
            if (payload.metrics.size() >= 64) return false;
            std::string_view metric_bytes;
            SparkplugMetric metric;
            if (!reader.read_bytes(metric_bytes) || !parse_metric(metric_bytes, metric)) {
                return false;
            }
            payload.metrics.push_back(std::move(metric));
        } else if (field == 3 && wire == 0) {
            std::uint64_t sequence;
            if (!reader.read_varint(sequence)) return false;
            payload.sequence = sequence;
        } else if (!reader.skip(wire)) {
            return false;
        }
    }
    return true;
}

bool sensor_metric(const std::string& name)
{
    return name == "uptime_ms" || name == "temperature_c" || name == "humidity_pct" ||
           name == "pressure_kpa" || name == "gas_ohm";
}

std::uint64_t measurement_timestamp(
    const SparkplugPayload& payload,
    const std::unordered_map<std::uint64_t, std::string>& aliases)
{
    std::optional<std::uint64_t> timestamp;
    for (const auto& metric : payload.metrics) {
        std::string name = metric.name;
        if (name.empty() && metric.alias) {
            const auto found = aliases.find(*metric.alias);
            if (found != aliases.end()) name = found->second;
        }
        if (!sensor_metric(name) || metric.is_null || !metric.value || !metric.timestamp_ms) continue;
        if (timestamp && *timestamp != *metric.timestamp_ms)
            throw std::runtime_error("Sensor metrics have inconsistent measurement timestamps");
        timestamp = metric.timestamp_ms;
    }
    // Historical metrics retain acquisition time independently of publication time.
    if (timestamp) return *timestamp;
    if (payload.timestamp_ms) return *payload.timestamp_ms;
    throw std::runtime_error("Sensor sample has no timestamp");
}

std::int64_t current_time_ms()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::string format_questdb_timestamp(std::uint64_t timestamp_ms)
{
    if (timestamp_ms > static_cast<std::uint64_t>(
                           std::numeric_limits<std::int64_t>::max())) {
        throw std::runtime_error("Sparkplug timestamp is outside the supported range");
    }

    const auto seconds = static_cast<std::time_t>(timestamp_ms / 1000U);
    std::tm utc{};
    if (gmtime_r(&seconds, &utc) == nullptr) {
        throw std::runtime_error("Could not convert Sparkplug timestamp to UTC");
    }

    char buffer[40];
    const auto milliseconds = static_cast<unsigned>(timestamp_ms % 1000U);
    const int length = std::snprintf(
        buffer, sizeof(buffer), "%04d-%02d-%02dT%02d:%02d:%02d.%03uZ",
        utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min,
        utc.tm_sec, milliseconds);
    if (length < 0 || static_cast<std::size_t>(length) >= sizeof(buffer)) {
        throw std::runtime_error("Could not format Sparkplug timestamp");
    }
    return buffer;
}

void append_varint(std::string& output, std::uint64_t value)
{
    while (value >= 0x80U) {
        output.push_back(static_cast<char>((value & 0x7fU) | 0x80U));
        value >>= 7;
    }
    output.push_back(static_cast<char>(value));
}

void append_uint_field(std::string& output, std::uint32_t field, std::uint64_t value)
{
    append_varint(output, (static_cast<std::uint64_t>(field) << 3U));
    append_varint(output, value);
}

void append_bytes_field(std::string& output, std::uint32_t field, std::string_view value)
{
    append_varint(output, (static_cast<std::uint64_t>(field) << 3U) | 2U);
    append_varint(output, value.size());
    output.append(value.data(), value.size());
}

std::string rebirth_command(std::uint64_t timestamp_ms)
{
    std::string metric;
    append_bytes_field(metric, 1, "Node Control/Rebirth");
    append_uint_field(metric, 3, timestamp_ms);
    append_uint_field(metric, 4, 11); // Sparkplug Boolean
    append_uint_field(metric, 14, 1); // boolean_value = true

    std::string payload;
    append_uint_field(payload, 1, timestamp_ms);
    append_bytes_field(payload, 2, metric);
    return payload;
}

std::optional<std::uint64_t> birth_death_sequence(const SparkplugPayload& payload)
{
    std::optional<std::uint64_t> result;
    for (const auto& metric : payload.metrics) {
        if (metric.name != "bdSeq") continue;
        if (result || metric.is_null || !metric.value ||
            !std::isfinite(*metric.value) || *metric.value < 0 ||
            *metric.value > 255 || std::floor(*metric.value) != *metric.value)
            return std::nullopt;
        result = static_cast<std::uint64_t>(*metric.value);
    }
    return result;
}

struct BirthDeathSession {
    std::optional<std::uint64_t> bd_seq;

    bool begin(const SparkplugPayload& birth)
    {
        const auto next = birth_death_sequence(birth);
        if (!next) throw std::runtime_error("NBIRTH has no valid bdSeq");
        const bool changed = bd_seq != next;
        bd_seq = next;
        return changed;
    }

    bool end(const SparkplugPayload& death)
    {
        const auto received = birth_death_sequence(death);
        if (!bd_seq || !received || *bd_seq != *received) return false;
        bd_seq.reset();
        return true;
    }
};

std::string host_state(bool online, std::int64_t timestamp_ms)
{
    return std::string("{\"online\":") + (online ? "true" : "false") +
           ",\"timestamp\":" + std::to_string(timestamp_ms) + "}";
}

static std::string db_connection()
{
    const char *password = std::getenv("QUESTDB_PASSWORD");
    if (password == nullptr || password[0] == '\0') {
        throw std::runtime_error("QUESTDB_PASSWORD environment variable is not set");
    }

    return "host=localhost port=8812 dbname=qdb user=admin password=" +
           std::string(password);
}

static void ensure_questdb_table()
{
    pqxx::connection conn(db_connection());
    pqxx::work txn(conn);
    txn.exec(
        "CREATE TABLE IF NOT EXISTS thingy91x_data ("
        "ts TIMESTAMP, device_id STRING, date_time DATE, "
        "temperature DOUBLE, humidity DOUBLE, airpressure DOUBLE, gas DOUBLE"
        ") TIMESTAMP(ts) PARTITION BY DAY;"
    );
    txn.exec(
        "CREATE TABLE IF NOT EXISTS thingy91x_logs ("
        "ts TIMESTAMP, event_at TIMESTAMP, device_id SYMBOL, level SYMBOL, "
        "event SYMBOL, uptime_ms LONG, value INT, message VARCHAR"
        ") TIMESTAMP(ts) PARTITION BY DAY TTL 7 DAYS;"
    );
    txn.exec(
        "CREATE TABLE IF NOT EXISTS esp32_t_data ("
        "ts TIMESTAMP, device_id STRING, date_time DATE, temperature DOUBLE, humidity DOUBLE"
        ") TIMESTAMP(ts) PARTITION BY DAY;"
    );
    txn.exec(
        "CREATE TABLE IF NOT EXISTS esp32_g_data ("
        "ts TIMESTAMP, device_id STRING, date_time DATE, air_quality DOUBLE"
        ") TIMESTAMP(ts) PARTITION BY DAY;"
    );
    txn.exec("ALTER TABLE esp32_g_data ADD COLUMN IF NOT EXISTS sensor_mv DOUBLE;");
    txn.exec("ALTER TABLE esp32_g_data ADD COLUMN IF NOT EXISTS rs_kohm DOUBLE;");
    txn.exec("ALTER TABLE esp32_g_data ADD COLUMN IF NOT EXISTS co2_ppm_est DOUBLE;");
    txn.commit();
}

using MetricAliases = std::unordered_map<std::uint64_t, std::string>;

struct Esp32Topic {
    std::string_view kind;
    std::string_view node;
    std::string_view device;
};

bool esp32_id(std::string_view id)
{
    return id == ESP32_GAS || id == ESP32_DHT;
}

std::optional<Esp32Topic> esp32_topic(std::string_view topic)
{
    if (topic.substr(0, SPARKPLUG_PREFIX.size()) != SPARKPLUG_PREFIX)
        return std::nullopt;
    topic.remove_prefix(SPARKPLUG_PREFIX.size());
    const auto separator = topic.find('/');
    if (separator == std::string_view::npos) return std::nullopt;
    const auto kind = topic.substr(0, separator);
    topic.remove_prefix(separator + 1);
    const auto device_separator = topic.find('/');
    const auto node = topic.substr(0, device_separator);
    if (!esp32_id(node)) return std::nullopt;
    if (device_separator == std::string_view::npos) {
        if (kind == "NBIRTH" || kind == "NDATA" || kind == "NDEATH")
            return Esp32Topic{kind, node, {}};
    } else {
        const auto device = topic.substr(device_separator + 1);
        if (esp32_id(device) && device != node &&
            (kind == "DBIRTH" || kind == "DDATA" || kind == "DDEATH"))
            return Esp32Topic{kind, node, device};
    }
    return std::nullopt;
}

struct Esp32Reading {
    std::string device;
    std::uint64_t measured_ms = 0;
    std::optional<double> temperature;
    std::optional<double> humidity;
    std::optional<double> air_quality;
    std::optional<double> sensor_mv;
    std::optional<double> rs_kohm;
    std::optional<double> co2_ppm_est;
};

Esp32Reading decode_esp32_reading(std::string_view device, const SparkplugPayload& payload,
                                  const MetricAliases& aliases)
{
    Esp32Reading reading;
    reading.device = std::string(device);
    std::optional<std::uint64_t> measured;
    for (const auto& metric : payload.metrics) {
        if (metric.is_null || !metric.value) continue;
        std::string_view name = metric.name;
        if (name.empty() && metric.alias) {
            const auto it = aliases.find(*metric.alias);
            if (it == aliases.end()) throw std::runtime_error("Unknown ESP32 metric alias");
            name = it->second;
        }
        std::optional<double>* field = nullptr;
        if (device == ESP32_DHT) {
            if (name == "temperature" || name == "temperature_c") field = &reading.temperature;
            if (name == "humidity" || name == "humidity_pct") field = &reading.humidity;
        } else {
            if (name == "air_quality") field = &reading.air_quality;
            if (name == "sensor_mv") field = &reading.sensor_mv;
            if (name == "rs_kohm") field = &reading.rs_kohm;
            if (name == "co2_ppm_est") field = &reading.co2_ppm_est;
        }
        if (!field) continue;
        if (!std::isfinite(*metric.value))
            throw std::runtime_error("Non-finite ESP32 metric");
        const auto time = metric.timestamp_ms ? metric.timestamp_ms : payload.timestamp_ms;
        if (!time || *time == 0 || *time > 253402300799999ULL ||
            (measured && *time != *measured))
            throw std::runtime_error("ESP32 sensor metrics have missing or inconsistent timestamps");
        measured = time;
        *field = metric.value;
    }
    if (!measured) throw std::runtime_error("No supported ESP32 measurements");
    reading.measured_ms = *measured;
    return reading;
}

void store_esp32_reading(const Esp32Reading& reading)
{
    pqxx::connection conn(db_connection());
    pqxx::work txn(conn);
    const auto timestamp = format_questdb_timestamp(reading.measured_ms);
    if (reading.device == ESP32_DHT) {
        txn.exec_params(
            "INSERT INTO esp32_t_data (ts, device_id, date_time, temperature, humidity) "
            "VALUES (now(), $1, cast(to_timestamp($2, 'yyyy-MM-ddTHH:mm:ss.SSSZ') as date), $3, $4);",
            reading.device, timestamp, reading.temperature, reading.humidity);
    } else {
        txn.exec_params(
            "INSERT INTO esp32_g_data (ts, device_id, date_time, air_quality, sensor_mv, rs_kohm, co2_ppm_est) "
            "VALUES (now(), $1, cast(to_timestamp($2, 'yyyy-MM-ddTHH:mm:ss.SSSZ') as date), $3, $4, $5, $6);",
            reading.device, timestamp, reading.air_quality, reading.sensor_mv,
            reading.rs_kohm, reading.co2_ppm_est);
    }
    txn.commit();
    std::cout << "Stored Sparkplug ESP32 reading from " << reading.device << std::endl;
}

MetricAliases esp32_aliases(const SparkplugPayload& payload)
{
    MetricAliases result;
    for (const auto& metric : payload.metrics) {
        if (metric.alias && !metric.name.empty()) result[*metric.alias] = metric.name;
    }
    return result;
}

struct Esp32Session {
    BirthDeathSession session;
    MetricAliases node_aliases;
    std::unordered_map<std::string, MetricAliases> devices;
};

class Esp32Sessions {
    std::unordered_map<std::string, Esp32Session> sessions;

public:
    void clear() { sessions.clear(); }

    bool needs_birth(const Esp32Topic& topic) const
    {
        if (topic.kind != "DDATA" && topic.kind != "NDATA") return false;
        const auto node = sessions.find(std::string(topic.node));
        return node == sessions.end() ||
               (topic.kind == "DDATA" && node->second.devices.count(std::string(topic.device)) == 0);
    }

    std::optional<Esp32Reading> handle(const Esp32Topic& topic, const SparkplugPayload& payload)
    {
        const auto node = std::string(topic.node);
        if (topic.kind == "NBIRTH") {
            Esp32Session fresh;
            fresh.session.begin(payload);
            fresh.node_aliases = esp32_aliases(payload);
            sessions.insert_or_assign(node, std::move(fresh));
            return std::nullopt;
        }
        const auto it = sessions.find(node);
        if (it == sessions.end()) return std::nullopt;
        auto& active = it->second;
        if (topic.kind == "NDEATH") {
            if (active.session.end(payload)) sessions.erase(it);
        } else if (topic.kind == "NDATA") {
            return decode_esp32_reading(topic.node, payload, active.node_aliases);
        } else if (topic.kind == "DBIRTH") {
            active.devices.insert_or_assign(std::string(topic.device), esp32_aliases(payload));
        } else if (topic.kind == "DDEATH") {
            active.devices.erase(std::string(topic.device));
        } else if (topic.kind == "DDATA") {
            const auto device = active.devices.find(std::string(topic.device));
            if (device != active.devices.end())
                return decode_esp32_reading(topic.device, payload, device->second);
        }
        return std::nullopt;
    }
};

struct DeviceEvent {
    const char* level;
    const char* name;
    const char* message;
};

// IDs correspond to enum device_log_event in the Thingy firmware.
constexpr DeviceEvent DEVICE_EVENTS[] = {
    {"INFO", "boot", "Thingy started"},
    {"ERR", "sensor_error", "BME680 sensor read failed"},
    {"ERR", "mqtt_error", "MQTT connection or send failed"},
    {"INFO", "batch_sent", "Measurements sent to MQTT"},
    {"WARN", "sample_dropped", "Sensor buffer full"},
    {"WARN", "log_overflow", "Log entries dropped from the device buffer"},
};

struct DeviceLog {
    const DeviceEvent* event;
    std::uint64_t event_at_ms;
    std::int64_t uptime_ms;
    std::int32_t value;
};

template<typename Integer>
bool read_log_field(std::string_view& line, Integer& value, char delimiter)
{
    if (line.empty()) return false;
    const auto end = line.find(delimiter);
    if (end == std::string_view::npos) return false;
    const auto result = std::from_chars(line.data(), line.data() + end, value);
    if (result.ec != std::errc{} || result.ptr != line.data() + end) return false;
    line.remove_prefix(end + 1);
    return true;
}

std::vector<DeviceLog> decode_device_logs(std::string_view bytes)
{
    if (bytes.size() > 384 || bytes.substr(0, 3) != "v1\n")
        throw std::runtime_error("Invalid device log header or size");
    bytes.remove_prefix(3);
    std::vector<DeviceLog> entries;
    while (!bytes.empty()) {
        unsigned int event_id;
        DeviceLog entry{};
        if (entries.size() >= 17 ||
            !read_log_field(bytes, event_id, ',') ||
            !read_log_field(bytes, entry.event_at_ms, ',') ||
            !read_log_field(bytes, entry.uptime_ms, ',') ||
            !read_log_field(bytes, entry.value, '\n') ||
            event_id == 0 || event_id > std::size(DEVICE_EVENTS) ||
            entry.uptime_ms < 0 || entry.event_at_ms > 253402300799999ULL) {
            throw std::runtime_error("Invalid device log entry");
        }
        entry.event = &DEVICE_EVENTS[event_id - 1];
        entries.push_back(entry);
    }
    if (entries.empty()) throw std::runtime_error("Empty device log payload");
    return entries;
}

void store_device_logs(std::string_view bytes)
{
    const auto entries = decode_device_logs(bytes);
    pqxx::connection conn(db_connection());
    pqxx::work txn(conn);
    for (const auto& entry : entries) {
        const auto event_at = entry.event_at_ms ?
            format_questdb_timestamp(entry.event_at_ms) : std::string{};
        txn.exec_params(
            "INSERT INTO thingy91x_logs "
            "(ts, event_at, device_id, level, event, uptime_ms, value, message) "
            "VALUES (now(), to_timestamp($1, 'yyyy-MM-ddTHH:mm:ss.SSSZ'), "
            "$2, $3, $4, $5, $6, $7);",
            event_at.empty() ? nullptr : event_at.c_str(), EDGE_NODE_ID, entry.event->level,
            entry.event->name, entry.uptime_ms, entry.value, entry.event->message);
    }
    txn.commit();
    std::cout << "Stored " << entries.size() << " Thingy log events in QuestDB" << std::endl;
}

void store_connection_status(bool online, std::uint64_t bd_seq)
{
    pqxx::connection conn(db_connection());
    pqxx::work txn(conn);
    // A Last Will can carry a timestamp prepared at connection time.
    // For status transitions, use the time the subscriber saw the message.
    txn.exec_params(
        "INSERT INTO thingy91x_logs (ts, event_at, device_id, level, event, value, message) "
        "VALUES (now(), now(), $1, 'INFO', $2, $3, $4);",
        EDGE_NODE_ID, online ? "connected" : "disconnected", bd_seq,
        online ? "Sparkplug session announced (NBIRTH)" : "Sparkplug session ended (NDEATH)");
    txn.commit();
}

class callback : public virtual mqtt::callback
{
private:
    using StatusWriter = void (*)(bool, std::uint64_t);
    mqtt::async_client& client;
    const StatusWriter write_status;
    std::mutex state_mutex;
    std::unordered_map<std::uint64_t, std::string> aliases;
    BirthDeathSession node_session;
    Esp32Sessions esp32_sessions;
    std::unordered_map<std::string, std::int64_t> esp32_last_rebirth;
    bool rebirth_requested = false;

    void request_rebirth()
    {
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            if (rebirth_requested) return;
            rebirth_requested = true;
        }
        try {
            client.publish(NODE_COMMAND_TOPIC,
                           rebirth_command(static_cast<std::uint64_t>(current_time_ms())),
                           NODE_COMMAND_QOS, false);
            std::cout << "Requested Sparkplug node rebirth" << std::endl;
        } catch (const mqtt::exception& e) {
            std::lock_guard<std::mutex> lock(state_mutex);
            rebirth_requested = false;
            std::cerr << "Could not request Sparkplug node rebirth: " << e.what() << std::endl;
        }
    }

    void handle_birth(const std::string& topic, std::string_view bytes)
    {
        SparkplugPayload payload;
        if (!parse_payload(bytes, payload)) {
            throw std::runtime_error("Malformed Sparkplug NBIRTH Protobuf payload");
        }

        std::optional<std::uint64_t> started_session;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            if (node_session.begin(payload)) started_session = node_session.bd_seq;
            aliases.clear();
            rebirth_requested = false;
            for (const auto& metric : payload.metrics) {
                if (metric.alias && !metric.name.empty() && metric.name != "bdSeq") {
                    aliases[*metric.alias] = metric.name;
                }
            }
            std::cout << "Received Sparkplug NBIRTH on " << topic << "; registered "
                      << aliases.size() << " metric aliases" << std::endl;
        }
        if (started_session) write_status(true, *started_session);
        // NBIRTH defines current state and aliases. All buffered measurements,
        // including the newest one, arrive separately as historical NDATA.
    }

    void handle_data(const std::string& topic, std::string_view bytes)
    {
        SparkplugPayload payload;
        if (!parse_payload(bytes, payload)) {
            throw std::runtime_error("Malformed Sparkplug NDATA Protobuf payload");
        }
        if (!payload.timestamp_ms) {
            throw std::runtime_error("Sparkplug NDATA has no payload timestamp");
        }
        std::unordered_map<std::uint64_t, std::string> known_aliases;
        {
            std::lock_guard<std::mutex> lock(state_mutex);
            known_aliases = aliases;
        }
        if (known_aliases.empty()) {
            request_rebirth();
            return;
        }

        std::unordered_map<std::string, double> values;
        for (const auto& metric : payload.metrics) {
            if (metric.is_null || !metric.value || !metric.alias) continue;
            const auto alias = known_aliases.find(*metric.alias);
            if (alias != known_aliases.end()) {
                values[alias->second] = *metric.value;
            }
        }
        if (values.size() < 5U) {
            request_rebirth();
            throw std::runtime_error("NDATA contains unknown or missing metric aliases");
        }

        const auto get = [&values](const char *name) -> double {
            const auto it = values.find(name);
            if (it == values.end()) {
                throw std::runtime_error(std::string("NDATA is missing metric ") + name);
            }
            return it->second;
        };

        const double temperature_c = get("temperature_c");
        const double humidity_pct = get("humidity_pct");
        const double pressure_kpa = get("pressure_kpa");
        const double gas_ohm = get("gas_ohm");
        const std::string device_id = topic.substr(topic.find_last_of('/') + 1);
        const std::string sample_timestamp = format_questdb_timestamp(
            measurement_timestamp(payload, known_aliases));

        pqxx::connection conn(db_connection());
        pqxx::work txn(conn);
        txn.exec_params(
            "INSERT INTO thingy91x_data "
            "(ts, date_time, device_id, temperature, humidity, airpressure, gas) "
            "VALUES (now(), "
            "cast(to_timestamp($1, 'yyyy-MM-ddTHH:mm:ss.SSSZ') as date), $2, $3, $4, $5, $6);",
            sample_timestamp, device_id, temperature_c, humidity_pct,
            pressure_kpa, gas_ohm);
        txn.commit();

        std::cout << "Stored Sparkplug "
                  << (topic.find("/NBIRTH/") != std::string::npos ? "NBIRTH" : "NDATA")
                  << " from " << device_id
                  << " (sequence " << payload.sequence.value_or(0) << ") in QuestDB"
                  << std::endl;
    }

public:
    explicit callback(mqtt::async_client& cli, StatusWriter writer = store_connection_status)
        : client(cli), write_status(writer) {}

    void reset_session()
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        node_session.bd_seq.reset();
        esp32_sessions.clear();
        esp32_last_rebirth.clear();
        aliases.clear();
        rebirth_requested = false;
    }

    void connected(const std::string& cause) override
    {
        (void)cause;
        std::cout << "MQTT connection established" << std::endl;
    }

    void connection_lost(const std::string& cause) override
    {
        std::lock_guard<std::mutex> lock(state_mutex);
        node_session.bd_seq.reset();
        esp32_sessions.clear();
        esp32_last_rebirth.clear();
        aliases.clear();
        rebirth_requested = false;
        std::cerr << "MQTT connection lost";
        if (!cause.empty()) std::cerr << ": " << cause;
        std::cerr << std::endl;
    }

    void message_arrived(mqtt::const_message_ptr msg) override
    {
        try {
            const std::string topic = msg->get_topic();
            const std::string payload_bytes = msg->to_string();
            const std::string_view bytes(payload_bytes.data(), payload_bytes.size());

            if (topic == DEVICE_LOG_TOPIC) {
                if (!msg->is_retained()) store_device_logs(bytes);
            } else if (const auto esp = esp32_topic(topic)) {
                if (msg->is_retained()) return;
                SparkplugPayload payload;
                if (!parse_payload(bytes, payload))
                    throw std::runtime_error("Malformed ESP32 Sparkplug payload");
                std::optional<Esp32Reading> reading;
                bool request_birth = false;
                const std::string node(esp->node);
                const auto now = current_time_ms();
                {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    if (esp32_sessions.needs_birth(*esp)) {
                        auto& last = esp32_last_rebirth[node];
                        if (now - last >= 30000) {
                            last = now;
                            request_birth = true;
                        }
                    } else {
                        reading = esp32_sessions.handle(*esp, payload);
                    }
                }
                if (request_birth)
                    client.publish(SPARKPLUG_PREFIX + "NCMD/" + node,
                                   rebirth_command(now), NODE_COMMAND_QOS, false);
                if (reading) store_esp32_reading(*reading);
            } else if (topic == THINGY_BIRTH_TOPIC) {
                handle_birth(topic, bytes);
            } else if (topic == THINGY_DATA_TOPIC) {
                handle_data(topic, bytes);
            } else if (topic == THINGY_DEATH_TOPIC) {
                SparkplugPayload death;
                if (!parse_payload(bytes, death))
                    throw std::runtime_error("Malformed Sparkplug NDEATH Protobuf payload");
                std::uint64_t closed_session;
                {
                    std::lock_guard<std::mutex> lock(state_mutex);
                    const auto previous = node_session.bd_seq;
                    if (!node_session.end(death)) {
                        std::cout << "Ignored NDEATH with missing or non-current bdSeq on "
                                  << topic << std::endl;
                        return;
                    }
                    closed_session = *previous;
                    aliases.clear();
                    rebirth_requested = false;
                }
                write_status(false, closed_session);
                std::cout << "Received Sparkplug NDEATH on " << topic << std::endl;
            }
        } catch (const std::exception& e) {
            std::cerr << "Error processing Thingy MQTT message: " << e.what() << std::endl;
        }
    }

    void delivery_complete(mqtt::delivery_token_ptr tok) override
    {
        (void)tok;
    }
};

} // namespace

int main(int argc, char* argv[])
{
    if (argc > 2) {
        std::cerr << "Usage: " << argv[0] << " [ca-certificate.pem]\n"
                  << "Pass the broker CA file if it is not in the system trust store.\n";
        return 2;
    }

    try {
        ensure_questdb_table();

        mqtt::async_client client(SERVER_ADDRESS, CLIENT_ID);
        callback cb(client);
        client.set_callback(cb);

        mqtt::ssl_options ssl_opts;
        ssl_opts.set_enable_server_cert_auth(true);
        if (argc == 2) {
            ssl_opts.set_trust_store(argv[1]);
        }

        while (true) {
            const auto state_timestamp_ms = current_time_ms();
            const mqtt::will_options state_will(
                STATE_TOPIC, host_state(false, state_timestamp_ms), 1, true);
            mqtt::connect_options conn_opts;
            conn_opts.set_clean_session(true);
            conn_opts.set_automatic_reconnect(false);
            conn_opts.set_will(state_will);
            conn_opts.set_ssl(ssl_opts);

            try {
                cb.reset_session();
                std::cout << "Connecting to " << SERVER_ADDRESS << "..." << std::endl;
                client.connect(conn_opts)->wait();
                client.subscribe(EDGE_TOPIC_FILTER, 1)->wait();
                client.subscribe(SPARKPLUG_PREFIX + "+/" + std::string(ESP32_GAS) + "/#", 1)->wait();
                client.subscribe(SPARKPLUG_PREFIX + "+/" + std::string(ESP32_DHT) + "/#", 1)->wait();
                client.subscribe(DEVICE_LOG_TOPIC, 1)->wait();
                client.publish(STATE_TOPIC, host_state(true, state_timestamp_ms), 1, true)->wait();
                std::cout << "Subscribed to Sparkplug data and published Host STATE"
                          << std::endl;
                while (client.is_connected()) {
                    std::this_thread::sleep_for(std::chrono::seconds(1));
                }
                std::cerr << "MQTT disconnected; retrying in 5 seconds" << std::endl;
            } catch (const std::exception& e) {
                std::cerr << "MQTT connection failed: " << e.what()
                          << "; retrying in 5 seconds" << std::endl;
                if (client.is_connected()) {
                    try {
                        client.publish(STATE_TOPIC,
                                       host_state(false, state_timestamp_ms), 1, true)->wait();
                        client.disconnect()->wait();
                    } catch (const std::exception& disconnect_error) {
                        std::cerr << "Could not close failed MQTT session cleanly: "
                                  << disconnect_error.what() << std::endl;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::seconds(5));
        }
    } catch (const std::exception& e) {
        std::cerr << "Subscriber error: " << e.what() << std::endl;
        return 1;
    }

    return 0;
}
