#pragma once
#include "DriverController.h"
#include <string>
#include <vector>

namespace ReportExporter {
    bool ExportHtml(
        const std::wstring& filePath,
        const std::vector<AppEventItem>& events,
        const std::vector<WatchedFolderItem>& folders,
        std::string& outError
    );

    bool ExportCsv(
        const std::wstring& filePath,
        const std::vector<AppEventItem>& events,
        std::string& outError
    );

    bool ExportJson(
        const std::wstring& filePath,
        const std::vector<AppEventItem>& events,
        const std::vector<WatchedFolderItem>& folders,
        std::string& outError
    );
}