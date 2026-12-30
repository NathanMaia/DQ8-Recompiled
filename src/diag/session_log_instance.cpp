// The game's session log, with the real probes. Never destroyed: the monitor
// thread may still write while the process exits.
#include "diag/session_log.h"

namespace dq8::diag {

SessionLog &SessionLog::instance() {
    static SessionLog *log = new SessionLog(Probes{readSystemInfo, readDriveInfo, sampleProcess});
    return *log;
}

}  // namespace dq8::diag
