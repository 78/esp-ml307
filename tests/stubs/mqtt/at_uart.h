#pragma once

#include "network_error.h"

#include <functional>
#include <list>
#include <memory>
#include <string>
#include <vector>

// The subset of AtUart used by Ml307Mqtt. The test plays the modem by calling
// Urc(); payloads are passed through instead of being hex encoded.
struct AtArgumentValue {
    std::string string_value;
    int int_value = 0;
};

struct AtError {
    NetworkError ToNetworkError() const { return NetworkError::AtCommandFailed(); }
    std::string ToString() const { return "AtError"; }
};
using AtResult = std::expected<void, AtError>;

typedef std::function<void(const std::string& command, const std::vector<AtArgumentValue>& arguments)> UrcCallback;

class AtUart {
public:
    AtResult SendCommand(const std::string&) { return {}; }
    AtResult SendCommandWithData(const std::string&, size_t, bool, const char*, size_t) { return {}; }
    std::list<UrcCallback>::iterator RegisterUrcCallback(UrcCallback callback) {
        return callbacks_.insert(callbacks_.end(), std::move(callback));
    }
    void UnregisterUrcCallback(std::list<UrcCallback>::iterator iterator) { callbacks_.erase(iterator); }
    std::string DecodeHex(const std::string& data) { return data; }

    void Urc(const std::string& command, const std::vector<AtArgumentValue>& arguments) {
        for (auto& callback : callbacks_) {
            callback(command, arguments);
        }
    }

private:
    std::list<UrcCallback> callbacks_;
};
