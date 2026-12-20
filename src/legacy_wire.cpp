#include "config.hpp"
namespace rt {
J legacy_body(const Inference &q) {
    J messages =
        J::array({{{"role", "system"},
                   {"content", "Return one JSON object with key action selected from actions."}},
                  {{"role", "user"}, {"content", q.context.dump()}}});
    J body = {{"model", q.model.at("model")},
              {"messages", messages},
              {"temperature", q.model.at("temperature")},
              {"max_tokens", q.model.at("max_output")}};

    return body;
}
} // namespace rt
