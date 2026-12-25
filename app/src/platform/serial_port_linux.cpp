#include "platform/serial_port.hpp"

namespace etvr::serial {

std::vector<PortInfo> list_ports() { return list_linux_ports("/dev", "/sys"); }

}  // namespace etvr::serial
