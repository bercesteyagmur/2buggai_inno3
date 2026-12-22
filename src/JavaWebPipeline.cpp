#include "JavaWebPipeline.h"

#include "FileCollector.h"
#include "ShellQuote.h"
#include "WebEnvironmentManager.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <iostream>
#include <regex>
#include <set>
#include <sstream>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace {

bool isJvmBackend(const Component& c) {
    return c.role == "backend" && (c.build == "maven" || c.build == "gradle");
}

// "backend server: maven compile" -> "server"; empty if the name has no component prefix
std::string componentPathOf(const std::string& stepName, std::string& role) {
    for (const std::string r : {"backend ", "frontend "}) {
        if (stepName.rfind(r, 0) != 0) continue;
        const size_t colon = stepName.find(':', r.size());
        if (colon == std::string::npos) return "";
        role = r.substr(0, r.size() - 1);
        return stepName.substr(r.size(), colon - r.size());
    }
    return "";
}

// Project-relative path of a file a tool reported, or "" if it is outside the project.
std::string relativeToProject(const fs::path& file, const fs::path& base, const fs::path& projectRoot) {
    fs::path p = file.is_relative() ? base / file : file;
    std::error_code ec;
    p = fs::weakly_canonical(p, ec);
    if (ec || !fs::is_regular_file(p)) return "";
    const std::string rel = p.lexically_relative(projectRoot).generic_string();
    if (rel.empty() || rel.rfind("..", 0) == 0) return "";
    return rel;
}

// javac / Maven / Gradle (Java and Kotlin) compiler messages.
std::vector<CodeError> parseJvm(const std::string& section, const fs::path& componentDir,
                                const fs::path& projectRoot) {
    static const std::vector<std::regex> patterns = {
        // Maven: [ERROR] /abs/Foo.java:[12,5] cannot find symbol
        std::regex(R"((?:\[(ERROR|WARNING)\]\s+)?(\S+\.(?:java|kt)):\[(\d+),\d+\]\s*(.*))"),
        // javac: /abs/Foo.java:12: error: cannot find symbol
        std::regex(R"(()(\S+\.java):(\d+):\s*(?:error|warning):\s*(.*))"),
        // Gradle Kotlin: e: file:///abs/Foo.kt:12:5 Unresolved reference
        std::regex(R"((e|w):\s+(?:file://)?(\S+\.kt):(\d+):\d+\s*(.*))"),
    };

    std::vector<CodeError> errors;
    std::istringstream stream(section);
    for (std::string line; std::getline(stream, line);) {
        for (const auto& re : patterns) {
            std::smatch m;
            if (!std::regex_search(line, m, re)) continue;
            const std::string level = m[1].str();
            if (level == "WARNING" || level == "w") break;   // warnings do not go into the fix loop

            const std::string rel = relativeToProject(m[2].str(), componentDir, projectRoot);
            if (rel.empty()) break;
            CodeError e;
            e.file = rel;
            e.line = std::stoi(m[3].str());
            e.message = m[4].str().substr(0, 400);
            e.severity = "error";
            e.tool = "javac";
            errors.push_back(e);
            break;
        }
    }
    return errors;
}

// Build command of one JVM backend, with the JDK the component asks for. Empty: no JDK.
std::string jvmCompileCommand(const fs::path& dir, const Component& c) {
    const std::string version = WebEnvironmentManager::normalizeJdkVersion(
        c.version.rfind("java ", 0) == 0 ? c.version.substr(5) : "");
    const std::string home = WebEnvironmentManager::jdkHome(version);
    if (home.empty()) return "";

    const bool maven = c.build == "maven";
    const std::string wrapper = maven ? "mvnw" : "gradlew";
    const bool hasWrapper = fs::exists(dir / wrapper) && (maven || fs::exists(dir / "gradle/wrapper/gradle-wrapper.jar"));
    const std::string tool = hasWrapper ? "chmod +x " + wrapper + " && ./" + wrapper : (maven ? "mvn" : "gradle");

    return WebEnvironmentManager::javaEnvFor(home)
        + (maven ? tool + " -B -q compile"
                 : tool + " classes -q -Dorg.gradle.java.home=" + ShellQuote::quote(home));
}

}  // namespace

bool JavaWebPipeline::applies(const std::string& projectRoot, const std::vector<Component>& components) {
    if (fs::exists(fs::path(projectRoot) / "composer.json")) return false;
    const bool backend = std::any_of(components.begin(), components.end(), isJvmBackend);
    const bool frontend = std::any_of(components.begin(), components.end(),
                                      [](const Component& c) { return c.role == "frontend"; });
    return backend && frontend;
}

std::vector<CodeError> JavaWebPipeline::parseErrors(const std::string& errorOutput, const std::string& projectRoot) {
    static const std::string head = "===== STEP: ";
    const fs::path root = fs::weakly_canonical(projectRoot);

    std::vector<CodeError> errors;
    std::set<std::string> seen;
    std::string step, section;

    auto flush = [&]() {
        std::string role;
        const std::string path = componentPathOf(step, role);
        if (section.empty() || path.empty()) {
            section.clear();
            return;
        }
        const fs::path dir = (root / path).lexically_normal();
        std::vector<CodeError> found;
        if (role == "backend") {
            found = parseJvm(section, dir, root);
        } else {
            // the WebPipeline parser resolves paths against the folder it gets: the frontend root
            for (CodeError e : WebPipeline::parseErrors(section, dir.string())) {
                const std::string rel = relativeToProject(e.file, dir, root);
                if (rel.empty()) continue;
                e.file = rel;
                found.push_back(e);
            }
        }
        for (CodeError& e : found) {
            e.step = step;
            e.component = path;
            if (seen.insert(e.file + ":" + std::to_string(e.line) + ":" + e.message).second) errors.push_back(e);
        }
        section.clear();
    };

    std::istringstream stream(errorOutput);
    for (std::string line; std::getline(stream, line);) {
        if (line.rfind(head, 0) == 0) {
            flush();
            step = line.substr(head.size(), line.find(" | ") - head.size());
            continue;
        }
        section += line + "\n";
    }
    flush();
    return errors;
}

int JavaWebPipeline::run(const WebPipelineOptions& options, const std::vector<Component>& components) {
    const std::string root = options.targetPath;
    const bool runtime = options.runtime;

    std::cout << "\n[JAVA+WEB] Java backend + frontend detected: setup, checks, AI review and fix loop "
                 "for both parts (use --stack legacy for the Java-only mode)\n";

    // Config files tie the two parts together (ports, API base URL, CORS, DB credentials).
    FileCollector collector;
    std::vector<std::string> configFiles;
    for (const auto& f : collector.collectConfigFiles(root, true)) {
        configFiles.push_back(fs::path(f).lexically_relative(root).generic_string());
    }

    PipelineHooks hooks;
    hooks.languages = {"java", "typescript", "javascript", "general"};
    for (const auto& c : components) {
        for (const auto& [lang, _] : c.languages) hooks.languages.insert(lang);
    }

    hooks.setup = [root, components]() { return WebEnvironmentManager::setupComponents(root, components, "setup"); };

    hooks.check = [root, components, runtime](const std::string&) {
        std::vector<SetupStep> steps;
        for (const auto& c : components) {
            const fs::path dir = (fs::path(root) / c.path).lexically_normal();
            if (isJvmBackend(c)) {
                // a submodule without its own wrapper is compiled by its parent build
                const bool parentBuilds = std::any_of(components.begin(), components.end(), [&](const Component& p) {
                    return &p != &c && isJvmBackend(p) && (p.path == "." || c.path.rfind(p.path + "/", 0) == 0);
                });
                if (parentBuilds && !fs::exists(dir / (c.build == "maven" ? "mvnw" : "gradlew"))) continue;

                const std::string name = "backend " + c.path + ": " + c.build + " compile";
                const std::string cmd = jvmCompileCommand(dir, c);
                steps.push_back(cmd.empty() ? SetupStep::skippedStep(name, "", "no matching JDK installed")
                                            : WebEnvironmentManager::runStep(name, dir.string(), cmd, "check"));
            } else if (c.role == "frontend") {
                for (SetupStep s : WebEnvironmentManager::runChecks(dir.string(), runtime)) {
                    s.name = "frontend " + c.path + ": " + s.name;
                    steps.push_back(s);
                }
            }
        }
        return steps;
    };

    hooks.parseErrors = [root](const std::string& output) { return parseErrors(output, root); };

    // Every fix sees the config files; a bug in one part often needs the other part to stay
    // consistent, so the note asks the model to keep the contract between them.
    hooks.context = [configFiles](const std::string&, const std::vector<std::string>&,
                                  const std::vector<CodeError>&) {
        FixContext context;
        context.files = configFiles;
        context.note = "This project has a Java backend and a JavaScript/TypeScript frontend that talk over HTTP/JSON. "
                       "Keep the contract between them consistent: JSON field names (Jackson uses getter/setter names), "
                       "endpoint paths and HTTP methods, request/response types, CORS origins, ports and API base URLs.";
        return context;
    };

    hooks.extendReport = [components, configFiles](json& report) {
        json list = json::array();
        for (const auto& c : components) {
            list.push_back({{"name", c.role + " " + c.path}, {"kind", c.build}, {"language", c.framework},
                            {"root", c.path}, {"service", c.service}});
        }
        report["stack"] = {{"components", list}, {"config_files", configFiles}};
    };

    WebPipelineOptions javaOptions = options;
    javaOptions.pipeline = "java_web";
    return WebPipeline::runWithHooks(javaOptions, hooks);
}
