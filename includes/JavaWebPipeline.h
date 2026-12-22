#ifndef INC_2BUGGAI_JAVAWEBPIPELINE_H
#define INC_2BUGGAI_JAVAWEBPIPELINE_H

#include <string>
#include <vector>

#include "LanguageDetector.h"   // Component
#include "WebPipeline.h"

// Java/Kotlin backend (Maven/Gradle) + JavaScript/TypeScript frontend in one repository.
// The legacy Java path only builds and runs the backend; this pipeline runs the shared
// setup -> checks -> AI review -> fix loop (WebPipeline::runWithHooks), so that bugs
// between backend and frontend (JSON field names, endpoint paths, CORS) can be found
// even when both parts build and start without errors.
class JavaWebPipeline {
public:
    // A Maven/Gradle backend and a frontend component, and no PHP project.
    static bool applies(const std::string& projectRoot, const std::vector<Component>& components);

    static int run(const WebPipelineOptions& options, const std::vector<Component>& components);

    // Splits the collected output ("===== STEP: backend <path>: ..." / "frontend <path>: ...")
    // and parses each section: javac/Maven/Gradle messages for the backend, the WebPipeline
    // parser (tsc, eslint, build) for the frontend. File paths are project-relative.
    static std::vector<CodeError> parseErrors(const std::string& errorOutput, const std::string& projectRoot);
};

#endif //INC_2BUGGAI_JAVAWEBPIPELINE_H
