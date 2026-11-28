#include "ReportExporter.h"

#include <ctime>
#include <fstream>
#include <sstream>

namespace {
    const char* EventTypeUa(FG_EVENT_TYPE t) {
        switch (t) {
        case FgEventCreated:  return "Створено";
        case FgEventModified: return "Змінено";
        case FgEventDeleted:  return "Видалено";
        case FgEventRenamed:  return "Перейменовано";
        default:              return "Інше";
        }
    }

    const char* EventCssClass(FG_EVENT_TYPE t) {
        switch (t) {
        case FgEventCreated:  return "created";
        case FgEventModified: return "modified";
        case FgEventDeleted:  return "deleted";
        case FgEventRenamed:  return "renamed";
        default:              return "";
        }
    }

    std::string EscapeHtml(const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s) {
            switch (c) {
            case '&':  out += "&amp;"; break;
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&#39;"; break;
            default:   out.push_back(c); break;
            }
        }
        return out;
    }

    std::string EscapeCsv(const std::string& s) {
        std::string out = "\"";
        for (char c : s) {
            if (c == '"') out += "\"\"";
            else out.push_back(c);
        }
        out.push_back('"');
        return out;
    }

    std::string EscapeJson(const std::string& s) {
        std::string out;
        out.reserve(s.size());
        for (unsigned char c : s) {
            switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                }
                else {
                    out.push_back(static_cast<char>(c));
                }
                break;
            }
        }
        return out;
    }

    std::string CurrentDateTimeStr() {
        std::time_t now = std::time(nullptr);
        std::tm localTm{};
        localtime_s(&localTm, &now);
        char buf[64];
        std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &localTm);
        return buf;
    }
}

bool ReportExporter::ExportHtml(
    const std::wstring& filePath,
    const std::vector<AppEventItem>& events,
    const std::vector<WatchedFolderItem>& folders,
    std::string& outError
) {
    std::ofstream out(filePath, std::ios::binary);
    if (!out.is_open()) {
        outError = "Не вдалося відкрити файл для запису.";
        return false;
    }

    size_t cCreated = 0, cModified = 0, cDeleted = 0, cRenamed = 0;
    for (const auto& ev : events) {
        switch (ev.eventType) {
        case FgEventCreated:  cCreated++; break;
        case FgEventModified: cModified++; break;
        case FgEventDeleted:  cDeleted++; break;
        case FgEventRenamed:  cRenamed++; break;
        default: break;
        }
    }

    out << "<!DOCTYPE html>\n<html lang=\"uk\">\n<head>\n<meta charset=\"UTF-8\">\n"
        << "<title>FolderGuard — Звіт моніторингу ФС</title>\n"
        << "<style>\n"
        << "body{font-family:'Segoe UI',system-ui,sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:32px;}\n"
        << ".wrap{max-width:1280px;margin:0 auto;}\n"
        << "h1{margin:0 0 6px;font-size:26px;color:#f8fafc;}\n"
        << ".sub{color:#94a3b8;font-size:14px;margin-bottom:24px;}\n"
        << ".cards{display:grid;grid-template-columns:repeat(auto-fit,minmax(170px,1fr));gap:14px;margin-bottom:24px;}\n"
        << ".card{background:#1e293b;border:1px solid #334155;border-radius:10px;padding:14px 18px;}\n"
        << ".card .lbl{font-size:12px;color:#94a3b8;text-transform:uppercase;letter-spacing:.04em;}\n"
        << ".card .val{font-size:26px;font-weight:700;margin-top:4px;}\n"
        << ".folders{background:#1e293b;border:1px solid #334155;border-radius:10px;padding:14px 18px;margin-bottom:24px;}\n"
        << ".folders h2{margin:0 0 8px;font-size:15px;color:#cbd5e1;}\n"
        << ".folders ul{margin:0;padding-left:18px;font-size:13px;color:#94a3b8;}\n"
        << "table{width:100%;border-collapse:collapse;background:#1e293b;border-radius:10px;overflow:hidden;border:1px solid #334155;font-size:13px;}\n"
        << "th,td{padding:10px 12px;text-align:left;border-bottom:1px solid #334155;vertical-align:top;}\n"
        << "th{background:#0b1220;color:#94a3b8;font-weight:600;text-transform:uppercase;font-size:11px;letter-spacing:.05em;}\n"
        << "tr:hover td{background:#26334a;}\n"
        << ".badge{display:inline-block;padding:2px 8px;border-radius:6px;font-size:11px;font-weight:600;}\n"
        << ".created{background:rgba(34,197,94,.18);color:#4ade80;border:1px solid rgba(74,222,128,.35);}\n"
        << ".modified{background:rgba(59,130,246,.18);color:#60a5fa;border:1px solid rgba(96,165,250,.35);}\n"
        << ".deleted{background:rgba(239,68,68,.18);color:#f87171;border:1px solid rgba(248,113,113,.35);}\n"
        << ".renamed{background:rgba(168,85,247,.18);color:#c084fc;border:1px solid rgba(192,132,252,.35);}\n"
        << ".mono{font-family:Consolas,monospace;word-break:break-all;}\n"
        << "</style>\n</head>\n<body>\n<div class=\"wrap\">\n"
        << "<h1>FolderGuard — Звіт моніторингу файлової системи</h1>\n"
        << "<div class=\"sub\">Сформовано: " << EscapeHtml(CurrentDateTimeStr()) << " | Драйвер ядра: Minifilter (FltMgr)</div>\n"
        << "<div class=\"cards\">"
        << "<div class=\"card\"><div class=\"lbl\">Усього подій</div><div class=\"val\">" << events.size() << "</div></div>"
        << "<div class=\"card\"><div class=\"lbl\">Створено</div><div class=\"val\" style=\"color:#4ade80\">" << cCreated << "</div></div>"
        << "<div class=\"card\"><div class=\"lbl\">Змінено</div><div class=\"val\" style=\"color:#60a5fa\">" << cModified << "</div></div>"
        << "<div class=\"card\"><div class=\"lbl\">Видалено</div><div class=\"val\" style=\"color:#f87171\">" << cDeleted << "</div></div>"
        << "<div class=\"card\"><div class=\"lbl\">Перейменовано</div><div class=\"val\" style=\"color:#c084fc\">" << cRenamed << "</div></div>"
        << "</div>\n";

    out << "<div class=\"folders\"><h2>Обрані папки під наглядом (" << folders.size() << ")</h2><ul>";
    for (const auto& f : folders) {
        out << "<li class=\"mono\">" << EscapeHtml(DriverController::WideToUtf8(f.winPath))
            << (f.includeSubfolders ? " [включно з підпапками]" : " [тільки корінь]")
            << (f.enabled ? "" : " [вимкнено]") << "</li>";
    }
    out << "</ul></div>\n";

    out << "<table><thead><tr><th>#</th><th>Час</th><th>Подія</th><th>Об'єкт</th><th>Процес (PID)</th><th>Шлях</th></tr></thead><tbody>\n";
    for (size_t i = 0; i < events.size(); i++) {
        const auto& ev = events[i];
        out << "<tr><td>" << ev.id << "</td>"
            << "<td class=\"mono\">" << EscapeHtml(ev.dateTimeLocal) << "</td>"
            << "<td><span class=\"badge " << EventCssClass(ev.eventType) << "\">" << EventTypeUa(ev.eventType) << "</span></td>"
            << "<td>" << (ev.isDirectory ? "Папка" : "Файл") << "</td>"
            << "<td>" << EscapeHtml(ev.processName) << " [" << ev.processId << "]</td>"
            << "<td class=\"mono\">" << EscapeHtml(ev.pathUtf8);
        if (!ev.newPathUtf8.empty()) {
            out << "<br><span style=\"color:#94a3b8\">&rarr; " << EscapeHtml(ev.newPathUtf8) << "</span>";
        }
        out << "</td></tr>\n";
    }
    out << "</tbody></table>\n</div>\n</body>\n</html>\n";
    return true;
}

bool ReportExporter::ExportCsv(
    const std::wstring& filePath,
    const std::vector<AppEventItem>& events,
    std::string& outError
) {
    std::ofstream out(filePath, std::ios::binary);
    if (!out.is_open()) {
        outError = "Не вдалося відкрити CSV-файл для запису.";
        return false;
    }

    const unsigned char bom[3] = { 0xEF, 0xBB, 0xBF };
    out.write(reinterpret_cast<const char*>(bom), 3);

    out << "ID,DateTime,Event,ObjectType,ProcessName,PID,Path,NewPath\n";
    for (const auto& ev : events) {
        out << ev.id << ","
            << EscapeCsv(ev.dateTimeLocal) << ","
            << EscapeCsv(EventTypeUa(ev.eventType)) << ","
            << EscapeCsv(ev.isDirectory ? "Folder" : "File") << ","
            << EscapeCsv(ev.processName) << ","
            << ev.processId << ","
            << EscapeCsv(ev.pathUtf8) << ","
            << EscapeCsv(ev.newPathUtf8) << "\n";
    }
    return true;
}

bool ReportExporter::ExportJson(
    const std::wstring& filePath,
    const std::vector<AppEventItem>& events,
    const std::vector<WatchedFolderItem>& folders,
    std::string& outError
) {
    std::ofstream out(filePath, std::ios::binary);
    if (!out.is_open()) {
        outError = "Не вдалося відкрити JSON-файл для запису.";
        return false;
    }

    out << "{\n  \"generatedAt\": \"" << EscapeJson(CurrentDateTimeStr()) << "\",\n"
        << "  \"watchedFolders\": [\n";
    for (size_t i = 0; i < folders.size(); i++) {
        out << "    {\"path\": \"" << EscapeJson(DriverController::WideToUtf8(folders[i].winPath))
            << "\", \"includeSubfolders\": " << (folders[i].includeSubfolders ? "true" : "false")
            << ", \"enabled\": " << (folders[i].enabled ? "true" : "false") << "}"
            << (i + 1 < folders.size() ? "," : "") << "\n";
    }
    out << "  ],\n  \"events\": [\n";
    for (size_t i = 0; i < events.size(); i++) {
        const auto& ev = events[i];
        out << "    {\"id\": " << ev.id
            << ", \"timestamp\": \"" << EscapeJson(ev.dateTimeLocal) << "\""
            << ", \"event\": \"" << EscapeJson(EventTypeUa(ev.eventType)) << "\""
            << ", \"isDirectory\": " << (ev.isDirectory ? "true" : "false")
            << ", \"process\": \"" << EscapeJson(ev.processName) << "\""
            << ", \"pid\": " << ev.processId
            << ", \"path\": \"" << EscapeJson(ev.pathUtf8) << "\""
            << ", \"newPath\": \"" << EscapeJson(ev.newPathUtf8) << "\"}"
            << (i + 1 < events.size() ? "," : "") << "\n";
    }
    out << "  ]\n}\n";
    return true;
}