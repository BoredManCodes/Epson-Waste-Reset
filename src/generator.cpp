#include "ewr/generator.h"
#include <iostream>
#include <fstream>
#include <filesystem>
#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <urlmon.h>
#else
#include <curl/curl.h>
#endif

using json = nlohmann::json;

namespace ewr {

    namespace {

        // Newest "schema_version" this build understands.
        constexpr int kMaxSchemaVersion = 4;

        bool IsValidDatabaseFile(const char* path)
        {
            std::ifstream f(path);
            if (!f.is_open())
                return false;
            try
            {
                json j;
                f >> j;
                if (!j.is_object() || j.empty())
                    return false;

                if (j.contains("schema_version"))
                {
                    // Versioned layout: { schema_version, models, specs, ... }
                    return j["schema_version"].is_number_integer()
                        && j["schema_version"].get<int>() <= kMaxSchemaVersion
                        && j.contains("models") && j["models"].is_object()
                        && j.contains("specs") && j["specs"].is_object();
                }

                // Legacy flat layout: { "<model>": { rkey, wkey, ... }, ... }
                for (auto& [key, val] : j.items())
                    if (!val.is_object())
                        return false;
                return true;
            }
            catch (const json::exception&)
            {
                return false;
            }
        }

        // Fills a model from an object holding rkey/wkey and either the legacy
        // addresses/reset arrays or the v4 pad_groups list. Returns false when
        // the entry has nothing to write.
        bool FillModel(const json& src, DbPrinterModel& model)
        {
            model.rkey = src.value("rkey", 0);
            model.wkey = src.value("wkey", "");

            if (src.contains("pad_groups") && src["pad_groups"].is_array())
            {
                for (const auto& g : src["pad_groups"])
                {
                    if (!g.contains("addresses") || !g["addresses"].is_array())
                        continue;
                    size_t before = model.addresses.size();
                    for (const auto& addr : g["addresses"])
                        model.addresses.push_back(addr.get<uint16_t>());
                    if (g.contains("reset") && g["reset"].is_array())
                        for (const auto& rst : g["reset"])
                            model.reset_values.push_back(rst.get<uint8_t>());
                    while (model.reset_values.size() < before + (model.addresses.size() - before))
                        model.reset_values.push_back(0x00);
                }
            }
            else
            {
                if (src.contains("addresses") && src["addresses"].is_array())
                    for (const auto& addr : src["addresses"])
                        model.addresses.push_back(addr.get<uint16_t>());
                if (src.contains("reset") && src["reset"].is_array())
                    for (const auto& rst : src["reset"])
                        model.reset_values.push_back(rst.get<uint8_t>());
            }

            while (model.reset_values.size() < model.addresses.size())
                model.reset_values.push_back(0x00);

            return !model.addresses.empty();
        }

    } // anonymous namespace

    bool UniversalGenerator::SyncDatabaseOTA()
    {
        const char* url = "https://raw.githubusercontent.com/RxNaison/Epson-Waste-Reset/main/database.json";
        const char* dest = "database.json.tmp";
        const char* final_dest = "database.json";
        bool ok = false;

#ifdef _WIN32
        HRESULT res = URLDownloadToFileA(NULL, url, dest, 0, NULL);
        ok = (res == S_OK);
#else
        CURL* curl = curl_easy_init();
        if (curl)
        {
            FILE* fp = fopen(dest, "wb");
            curl_easy_setopt(curl, CURLOPT_URL, url);
            curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
            curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
            CURLcode res = curl_easy_perform(curl);
            curl_easy_cleanup(curl);
            fclose(fp);
            ok = (res == CURLE_OK);
        }
#endif
        // Replace the cached database only if the download parses as a
        // format we understand, so a bad or newer-than-supported upstream
        // file cannot clobber a working cache.
        std::error_code ec;
        if (ok && IsValidDatabaseFile(dest))
        {
            std::filesystem::remove(final_dest, ec);
            std::filesystem::rename(dest, final_dest, ec);
            return !ec;
        }
        std::filesystem::remove(dest, ec);
        return false;
    }

    bool UniversalGenerator::LoadDatabase(const std::string& filepath)
    {
        std::ifstream file(filepath);
        if (!file.is_open())
            return false;

        try
        {
            json j;
            file >> j;
            database.clear();

            if (j.contains("schema_version"))
            {
                if (!j["schema_version"].is_number_integer()
                    || j["schema_version"].get<int>() > kMaxSchemaVersion)
                {
                    std::cerr << "[!] Database schema is newer than this build supports; update EWR." << std::endl;
                    return false;
                }

                const json empty = json::object();
                const json& specs = j.contains("specs") ? j["specs"] : empty;

                for (auto& [name, m] : j.at("models").items())
                {
                    if (!m.is_object())
                        continue;

                    const json* src = &m;
                    if (m.contains("spec") && m["spec"].is_string())
                    {
                        auto it = specs.find(m["spec"].get<std::string>());
                        if (it == specs.end())
                            continue;
                        src = &*it;
                    }

                    DbPrinterModel model;
                    model.name = name;
                    if (!FillModel(*src, model))
                        continue;

                    // Alias names (e.g. "L87X") share the same payload.
                    if (m.contains("aliases") && m["aliases"].is_array())
                    {
                        for (const auto& al : m["aliases"])
                        {
                            if (!al.is_string())
                                continue;
                            std::string an = al.get<std::string>();
                            if (an.empty() || an == name || j["models"].contains(an))
                                continue;
                            DbPrinterModel copy = model;
                            copy.name = an;
                            database.emplace(an, std::move(copy));
                        }
                    }
                    database[name] = std::move(model);
                }
                return true;
            }

            for (auto& [key, val] : j.items())
            {
                if (!val.is_object())
                    continue; // metadata keys

                DbPrinterModel model;
                model.name = key;
                if (!FillModel(val, model))
                    continue;
                database[key] = std::move(model);
            }
            return true;
        }
        catch (const json::exception& e)
        {
            std::cerr << "[!] JSON Parse Error: " << e.what() << std::endl;
            return false;
        }
    }

    bool UniversalGenerator::IsEmpty() const
    {
        return database.empty();
    }

    std::vector<DbPrinterModel> UniversalGenerator::GetAvailableModels() const
    {
        std::vector<DbPrinterModel> models;
        models.reserve(database.size());

        for (const auto& pair : database)
            models.push_back(pair.second);

        return models;
    }

    std::vector<unsigned char> UniversalGenerator::GenerateWritePacket(uint16_t rkey, uint16_t address, uint8_t value, const std::string& wkey) const
    {
        uint8_t c = 0x42; // '|B' command
        uint8_t not_c = ~c & 0xFF;
        uint8_t shift_c = ((c >> 1) & 0x7F) | ((c << 7) & 0x80);

        std::vector<unsigned char> inner;
        inner.push_back(rkey & 0xFF);         // rkey Low
        inner.push_back((rkey >> 8) & 0xFF);  // rkey High
        inner.push_back(c);
        inner.push_back(not_c);
        inner.push_back(shift_c);
        inner.push_back(address & 0xFF);      // addr Low
        inner.push_back((address >> 8) & 0xFF); // addr High
        inner.push_back(value);               // reset value (e.g., 0x00)
        inner.insert(inner.end(), wkey.begin(), wkey.end());

        std::vector<unsigned char> epson_cmd;
        epson_cmd.push_back(0x7C); // '|'
        epson_cmd.push_back(0x7C); // '|'
        uint16_t len = inner.size();
        epson_cmd.push_back(len & 0xFF);      // inner_len Low
        epson_cmd.push_back((len >> 8) & 0xFF); // inner_len High
        epson_cmd.insert(epson_cmd.end(), inner.begin(), inner.end());

        // Wrap in IEEE 1284.4 D4 Header (EPSON-CTRL: 0x02, 0x02)
        std::vector<unsigned char> d4;
        d4.push_back(0x02); // psid
        d4.push_back(0x02); // ssid
        uint16_t d4_len = epson_cmd.size() + 6;
        d4.push_back((d4_len >> 8) & 0xFF);
        d4.push_back(d4_len & 0xFF);
        d4.push_back(0x00); // credit: MUST be 0 here to prevent overflow
        d4.push_back(0x00); // control
        d4.insert(d4.end(), epson_cmd.begin(), epson_cmd.end());

        return d4;
    }

    std::vector<std::vector<unsigned char>> UniversalGenerator::GenerateSequence(const DbPrinterModel& model) const
    {
        std::vector<std::vector<unsigned char>> sequence;

        // Enter IEEE 1284.4 Packet Mode (3 Null bytes RESTORED)
        const unsigned char ejl_init[] = {
            0x00, 0x00, 0x00, 0x1B, 0x01, '@', 'E', 'J', 'L', ' ', '1', '2', '8', '4', '.', '4', '\n',
            '@', 'E', 'J', 'L', '\n',
            '@', 'E', 'J', 'L', '\n'
        };
        sequence.push_back(std::vector<unsigned char>(std::begin(ejl_init), std::end(ejl_init)));

        // D4 Init (Targeting PSID=0x00, SSID=0x00)
        const unsigned char d4_init[] = {
            0x00, 0x00, 0x00, 0x08, 0x01, 0x00, 0x00, 0x10
        };
        sequence.push_back(std::vector<unsigned char>(std::begin(d4_init), std::end(d4_init)));

        // D4 OpenChannel (Targeting EPSON-CTRL 0x02, 0x02)
        const unsigned char d4_open[] = {
            0x00, 0x00, 0x00, 0x11, 0x01, 0x00, 0x01,
            0x02, 0x02, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00
        };
        sequence.push_back(std::vector<unsigned char>(std::begin(d4_open), std::end(d4_open)));

        // IEEE 1284.4 Protocol Maintenance Packets
        const unsigned char d4_credit_grant[] = {
            0x00, 0x00, 0x00, 0x0B, 0x01, 0x00, 0x03, 0x02, 0x02, 0x00, 0x01
        };
        const unsigned char d4_credit_req[] = {
            0x00, 0x00, 0x00, 0x0D, 0x01, 0x00, 0x04, 0x02, 0x02, 0xFF, 0xFF, 0x00, 0x01
        };

        for (size_t i = 0; i < model.addresses.size(); ++i)
        {
            sequence.push_back(std::vector<unsigned char>(std::begin(d4_credit_grant), std::end(d4_credit_grant)));
            sequence.push_back(std::vector<unsigned char>(std::begin(d4_credit_req), std::end(d4_credit_req)));
            sequence.push_back(GenerateWritePacket(model.rkey, model.addresses[i], model.reset_values[i], model.wkey));
        }

        return sequence;
    }

} // namespace ewr