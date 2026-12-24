/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Copyright (C) 2022-2025, Verdant Consultants, LLC.
 */

#ifdef __unix__

#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <sstream>

#include "gs_http_client.h"
#include "logging_tools.h"
#include "httplib.h"

namespace golf_sim {

namespace {

httplib::Headers BuildInternalAuthHeaders() {
    httplib::Headers headers;
    std::string token;
    if (const char* env_tok = std::getenv("PITRAC_INTERNAL_TOKEN"); env_tok && *env_tok) {
        token = env_tok;
    } else {
        const char* tok_file = std::getenv("PITRAC_INTERNAL_TOKEN_FILE");
        std::ifstream f((tok_file && *tok_file) ? tok_file : "/etc/pitrac/internal.token");
        if (f.is_open()) {
            std::getline(f, token);
        }
    }
    while (!token.empty() && (token.back() == '\r' || token.back() == '\n' || token.back() == ' ' || token.back() == '\t')) {
        token.pop_back();
    }
    if (!token.empty()) {
        headers.emplace("X-PiTrac-Internal-Token", token);
    }
    return headers;
}

}  // namespace

std::string GsHttpClient::host_ = "localhost";
int GsHttpClient::port_ = 8080;

void GsHttpClient::Init(const std::string& host, int port) {
    host_ = host;
    port_ = port;
}

std::string GsHttpClient::FetchConfig() {
    try {
        httplib::Client cli(host_, port_);
        cli.set_connection_timeout(2);
        cli.set_read_timeout(5);

        auto res = cli.Get("/api/internal/config", BuildInternalAuthHeaders());

        if (!res || res->status != 200) {
            GS_LOG_MSG(error, "Config fetch failed (status " +
                std::to_string(res ? res->status : 0) + ")");
            return "";
        }
        return res->body;
    } catch (const std::exception& e) {
        GS_LOG_MSG(error, "Config fetch exception: " + std::string(e.what()));
        return "";
    }
}

std::string GsHttpClient::GetInternalJson(const std::string& path) {
    try {
        httplib::Client cli(host_, port_);
        cli.set_connection_timeout(1);
        cli.set_read_timeout(1);

        auto res = cli.Get(path, BuildInternalAuthHeaders());
        if (!res || res->status != 200) {
            return "";
        }
        return res->body;
    } catch (const std::exception&) {
        return "";
    }
}

std::string GsHttpClient::PostResult(const std::string& json_body) {
    try {
        httplib::Client cli(host_, port_);
        cli.set_connection_timeout(1);
        cli.set_read_timeout(1);

        auto res = cli.Post("/api/internal/shot-result", BuildInternalAuthHeaders(), json_body, "application/json");

        if (!res) {
            GS_LOG_MSG(warning, "HTTP POST to web server failed (no response)");
        } else if (res->status != 200) {
            GS_LOG_MSG(warning, "HTTP POST returned status " + std::to_string(res->status));
        } else {
            return res->body;
        }
    } catch (const std::exception& e) {
        GS_LOG_MSG(warning, "HTTP POST exception: " + std::string(e.what()));
    }
    return "";
}

void GsHttpClient::PostImageReady(const std::string& filename) {
    try {
        httplib::Client cli(host_, port_);
        cli.set_connection_timeout(1);
        cli.set_read_timeout(1);

        std::string json = "{\"filename\":\"" + filename + "\"}";
        auto res = cli.Post("/api/internal/image-ready", BuildInternalAuthHeaders(), json, "application/json");

        if (!res) {
            GS_LOG_MSG(warning, "HTTP POST image-ready failed (no response)");
        }
    } catch (const std::exception& e) {
        GS_LOG_MSG(warning, "HTTP POST image-ready exception: " + std::string(e.what()));
    }
}

bool GsHttpClient::PostInternalJson(const std::string& path, const std::string& json_body) {
    try {
        httplib::Client cli(host_, port_);
        cli.set_connection_timeout(1);
        cli.set_read_timeout(1);

        auto res = cli.Post(path, BuildInternalAuthHeaders(), json_body, "application/json");
        if (!res || res->status != 200) {
            GS_LOG_MSG(warning, "HTTP POST " + path + " failed (status " +
                std::to_string(res ? res->status : 0) + ")");
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        GS_LOG_MSG(warning, "HTTP POST " + path + " exception: " + std::string(e.what()));
        return false;
    }
}

bool GsHttpClient::PutJson(const std::string& path, const std::string& json_body) {
    try {
        httplib::Client cli(host_, port_);
        cli.set_connection_timeout(2);
        cli.set_read_timeout(5);

        auto res = cli.Put(path, BuildInternalAuthHeaders(), json_body, "application/json");
        if (!res) {
            GS_LOG_MSG(error, "HTTP PUT " + path + " failed (no response)");
            return false;
        }
        if (res->status != 200) {
            GS_LOG_MSG(error, "HTTP PUT " + path + " returned " + std::to_string(res->status) + ": " + res->body);
            return false;
        }
        return true;
    } catch (const std::exception& e) {
        GS_LOG_MSG(warning, "HTTP PUT exception: " + std::string(e.what()));
        return false;
    }
}

bool GsHttpClient::PutConfigValue(const std::string& key, const std::string& json_value) {
    if (!PutJson("/api/internal/config/" + key, "{\"value\": " + json_value + "}")) {
        GS_LOG_MSG(error, "Failed to save calibration value " + key + " to the web server.");
        return false;
    }
    GS_LOG_MSG(info, "Saved calibration: " + key + " = " + json_value);
    return true;
}

bool GsHttpClient::UpdateCalibration(const std::string& key, double value) {
    return PutConfigValue(key, FormatAsJson(value));
}

bool GsHttpClient::UpdateCalibration(const std::string& key, const std::vector<double>& values) {
    return PutConfigValue(key, FormatAsJson(values));
}

std::string GsHttpClient::FormatAsJson(double value) {
    std::stringstream ss;
    ss << std::setprecision(10) << value;
    return ss.str();
}

std::string GsHttpClient::FormatAsJson(const std::vector<double>& values) {
    std::stringstream ss;
    ss << "[";
    for (size_t i = 0; i < values.size(); ++i) {
        if (i > 0) ss << ", ";
        ss << std::setprecision(10) << values[i];
    }
    ss << "]";
    return ss.str();
}

} // namespace golf_sim

#endif
