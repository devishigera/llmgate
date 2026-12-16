#include "llmgate/eval/runner.h"

#include <algorithm>

namespace llmgate::eval {

TargetResult run_target(const Dataset& dataset, const std::string& name, const std::string& model,
                        const Sender& send, const Progress& progress) {
    TargetResult result;
    result.name = name;
    result.model = model;
    result.attempts.reserve(dataset.cases.size());

    for (const TestCase& tc : dataset.cases) {
        const SendResult sent = send(model, tc);

        Attempt a;
        a.case_id = tc.id;
        a.answered = sent.answered;
        a.http_status = sent.http_status;
        a.error_code = sent.error_code;
        a.provider = sent.provider;
        a.cached = sent.cached;
        a.tokens = sent.tokens;
        a.latency_ms = sent.latency_ms;
        if (sent.answered) {
            a.answer = sent.content;
            a.score = score_answer(tc, sent.content);
        }
        result.attempts.push_back(std::move(a));
        if (progress) progress(result.attempts.size(), dataset.cases.size(), result.attempts.back());
    }
    return result;
}

Dataset filter_by_tags(const Dataset& dataset, const std::vector<std::string>& tags) {
    if (tags.empty()) return dataset;
    Dataset out;
    out.name = dataset.name;
    for (const TestCase& tc : dataset.cases) {
        const bool selected = std::any_of(tc.tags.begin(), tc.tags.end(), [&](const std::string& t) {
            return std::find(tags.begin(), tags.end(), t) != tags.end();
        });
        if (selected) out.cases.push_back(tc);
    }
    return out;
}

}  // namespace llmgate::eval
