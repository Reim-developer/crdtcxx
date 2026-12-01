#include "crdtcxx/error.hxx"

namespace crdt {
namespace {

class crdt_category : public std::error_category {
public:
    const char* name() const noexcept override { return "crdt"; }
    std::string message(int ev) const override {
        switch (static_cast<errc>(ev)) {
            case errc::ok: return "ok";
            case errc::invalid_argument: return "invalid argument";
            case errc::not_found: return "not found";
            case errc::type_mismatch: return "type mismatch";
            case errc::bad_data: return "bad data";
            case errc::no_memory: return "out of memory";
            case errc::internal_error: return "internal error";
            case errc::transaction_open:
                return "a transaction is already open on this doc";
            case errc::needs_snapshot:
                return "the peer is behind the pruned frontier; "
                       "send a snapshot instead";
            case errc::nothing_to_undo: return "nothing to undo";
            case errc::nothing_to_redo: return "nothing to redo";
        }
        return "unknown error";
    }
};

}  // namespace

const std::error_category& error_category() noexcept {
    static const crdt_category instance;
    return instance;
}

std::error_code make_error_code(errc e) noexcept {
    return std::error_code(static_cast<int>(e), error_category());
}

}  // namespace crdt
