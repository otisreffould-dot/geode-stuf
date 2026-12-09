// RL State Server
// Streams one JSON line of player state per frame to a local TCP client and
// waits for a one-line command before advancing (lockstep), so a Python
// agent controls the game frame by frame.
//
// Protocol (newline-delimited, localhost only):
//   mod  -> client : {"frame":..,"percent":..,"x":..,"y":..,...,"obs":[[dx,dy,w,h,type],...]}
//   client -> mod  : "0"      release jump, advance one frame
//                    "1"      hold jump, advance one frame
//                    "R"      restart the level, advance
//                    "T 4.0"  set game time scale (does not advance)

// Socket headers must come before Geode headers on Windows.
#ifdef _WIN32
    #include <winsock2.h>
    #include <ws2tcpip.h>
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <netinet/tcp.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <errno.h>
#endif

#include <Geode/Geode.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <algorithm>
#include <cstdlib>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

using namespace geode::prelude;

#ifndef MSG_NOSIGNAL
    #define MSG_NOSIGNAL 0
#endif

// ---------------------------------------------------------------- sockets --

namespace net {
#ifdef _WIN32
    using Sock = SOCKET;
    constexpr Sock kBad = INVALID_SOCKET;
    inline void init() { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); }
    inline void closeSock(Sock s) { closesocket(s); }
    inline void setNonBlocking(Sock s, bool on) { u_long m = on ? 1 : 0; ioctlsocket(s, FIONBIO, &m); }
    inline void setRecvTimeout(Sock s, int ms) {
        DWORD t = ms;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&t), sizeof(t));
    }
    inline bool wasTimeout() { return WSAGetLastError() == WSAETIMEDOUT; }
#else
    using Sock = int;
    constexpr Sock kBad = -1;
    inline void init() {}
    inline void closeSock(Sock s) { close(s); }
    inline void setNonBlocking(Sock s, bool on) {
        int f = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, on ? (f | O_NONBLOCK) : (f & ~O_NONBLOCK));
    }
    inline void setRecvTimeout(Sock s, int ms) {
        timeval tv{ms / 1000, (ms % 1000) * 1000};
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    inline bool wasTimeout() { return errno == EAGAIN || errno == EWOULDBLOCK; }
#endif
}

enum class Read { Line, Timeout, Closed };

class Server {
    net::Sock m_listen = net::kBad;
    net::Sock m_client = net::kBad;
    std::string m_buf;

public:
    bool listening() const { return m_listen != net::kBad; }
    bool connected() const { return m_client != net::kBad; }

    void start(int port) {
        if (listening()) return;
        m_listen = socket(AF_INET, SOCK_STREAM, 0);
        if (m_listen == net::kBad) {
            log::error("RL State Server: could not create socket");
            return;
        }
        int yes = 1;
        setsockopt(m_listen, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes), sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK); // localhost only
        addr.sin_port = htons(static_cast<uint16_t>(port));

        if (bind(m_listen, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(m_listen, 1) != 0) {
            log::error("RL State Server: could not bind/listen on port {}", port);
            net::closeSock(m_listen);
            m_listen = net::kBad;
            return;
        }
        net::setNonBlocking(m_listen, true);
        log::info("RL State Server: listening on 127.0.0.1:{}", port);
    }

    void acceptClient() {
        if (!listening() || connected()) return;
        net::Sock c = accept(m_listen, nullptr, nullptr);
        if (c == net::kBad) return;
        net::setNonBlocking(c, false);
        net::setRecvTimeout(c, 1000); // never stall the game for more than 1s per frame
        int one = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
        m_client = c;
        m_buf.clear();
        log::info("RL State Server: client connected");
    }

    void drop() {
        if (connected()) net::closeSock(m_client);
        m_client = net::kBad;
        m_buf.clear();
        log::info("RL State Server: client disconnected");
    }

    bool send(std::string s) {
        if (!connected()) return false;
        s.push_back('\n');
        size_t off = 0;
        while (off < s.size()) {
            auto n = ::send(m_client, s.data() + off, static_cast<int>(s.size() - off), MSG_NOSIGNAL);
            if (n <= 0) {
                drop();
                return false;
            }
            off += static_cast<size_t>(n);
        }
        return true;
    }

    Read readLine(std::string& out) {
        for (;;) {
            auto pos = m_buf.find('\n');
            if (pos != std::string::npos) {
                out = m_buf.substr(0, pos);
                m_buf.erase(0, pos + 1);
                if (!out.empty() && out.back() == '\r') out.pop_back();
                return Read::Line;
            }
            char tmp[256];
            auto n = recv(m_client, tmp, sizeof(tmp), 0);
            if (n == 0) {
                drop();
                return Read::Closed;
            }
            if (n < 0) {
                if (net::wasTimeout()) return Read::Timeout;
                drop();
                return Read::Closed;
            }
            m_buf.append(tmp, static_cast<size_t>(n));
        }
    }
};

static Server& server() {
    static Server s;
    return s;
}

$on_mod(Loaded) {
    net::init();
    server().start(static_cast<int>(Mod::get()->getSettingValue<int64_t>("port")));
}

// ------------------------------------------------------------- game state --

struct Obj {
    float x, y, w, h; // center position and size
    int type;         // GameObjectType as an int (hazard, solid, portal, pad, ...)
};

static const char* modeName(PlayerObject* p) {
    if (p->m_isShip) return "ship";
    if (p->m_isBird) return "ufo";
    if (p->m_isBall) return "ball";
    if (p->m_isDart) return "wave";
    if (p->m_isRobot) return "robot";
    if (p->m_isSpider) return "spider";
    if (p->m_isSwing) return "swing";
    return "cube";
}

#include <Geode/modify/PlayLayer.hpp>

class $modify(RLPlayLayer, PlayLayer) {
    struct Fields {
        std::vector<Obj> objs; // non-decoration objects, sorted by x
        uint64_t frame = 0;
        bool held = false;
        bool dead = false;
        bool complete = false;
    };

    // Cache obstacle geometry once per level load.
    void setupHasCompleted() {
        PlayLayer::setupHasCompleted();

        auto& objs = m_fields->objs;
        objs.clear();
        for (auto obj : CCArrayExt<GameObject*>(m_objects)) {
            if (obj->m_objectType == GameObjectType::Decoration) continue;
            auto r = obj->getObjectRect();
            objs.push_back({
                r.origin.x + r.size.width / 2.f,
                r.origin.y + r.size.height / 2.f,
                r.size.width,
                r.size.height,
                static_cast<int>(obj->m_objectType),
            });
        }
        std::sort(objs.begin(), objs.end(), [](const Obj& a, const Obj& b) { return a.x < b.x; });
        log::info("RL State Server: cached {} objects", objs.size());
    }

    void destroyPlayer(PlayerObject* player, GameObject* obj) {
        PlayLayer::destroyPlayer(player, obj);
        if (m_player1 && m_player1->m_isDead) m_fields->dead = true;
    }

    void levelComplete() {
        PlayLayer::levelComplete();
        m_fields->complete = true;
    }

    void resetLevel() {
        PlayLayer::resetLevel();
        m_fields->dead = false;
        m_fields->complete = false;
        m_fields->held = false;
        m_fields->frame = 0;
    }

    void setHeld(bool down) {
        if (m_fields->held == down) return;
        m_fields->held = down;
        // NOTE: if this doesn't compile, check the pushButton/releaseButton
        // signatures in your Geode bindings (GJBaseGameLayer).
        if (down) this->pushButton(1, true);
        else this->releaseButton(1, true);
    }

    std::string buildState() {
        auto* p = m_player1;
        float px = p->getPositionX();
        float py = p->getPositionY();

        // Cube/ball/robot/spider need to be on the ground to act; the rest can always act.
        bool groundMode = !(p->m_isShip || p->m_isBird || p->m_isDart || p->m_isSwing);
        bool canJump = groundMode ? p->m_isOnGround : true;

        std::ostringstream o;
        o << std::boolalpha << std::fixed << std::setprecision(3);
        o << "{\"frame\":" << m_fields->frame
          << ",\"percent\":" << this->getCurrentPercent()
          << ",\"x\":" << px
          << ",\"y\":" << py
          << ",\"y_vel\":" << p->m_yVelocity
          << ",\"speed\":" << p->m_playerSpeed
          << ",\"on_ground\":" << static_cast<bool>(p->m_isOnGround)
          << ",\"can_jump\":" << canJump
          << ",\"mode\":\"" << modeName(p) << "\""
          << ",\"upside_down\":" << static_cast<bool>(p->m_isUpsideDown)
          << ",\"mini\":" << (p->m_vehicleSize < 1.f)
          << ",\"dead\":" << m_fields->dead
          << ",\"complete\":" << m_fields->complete
          << ",\"obs\":[";

        // Objects from a little behind the player to a fixed distance ahead
        // (30 units = 1 block), positions relative to the player.
        constexpr float kBehind = 30.f;
        constexpr float kAhead = 600.f;
        constexpr size_t kMax = 48;

        auto& objs = m_fields->objs;
        auto it = std::lower_bound(objs.begin(), objs.end(), px - kBehind,
            [](const Obj& a, float v) { return a.x < v; });

        size_t n = 0;
        for (; it != objs.end() && it->x <= px + kAhead && n < kMax; ++it, ++n) {
            if (n) o << ',';
            o << '[' << (it->x - px) << ',' << (it->y - py) << ','
              << it->w << ',' << it->h << ',' << it->type << ']';
        }
        o << "]}";
        return o.str();
    }

    // Returns true if the command should let the game advance a frame.
    bool handleCommand(const std::string& line) {
        if (line.empty()) return false;
        switch (line[0]) {
            case '0':
                setHeld(false);
                return true;
            case '1':
                setHeld(true);
                return true;
            case 'R':
                setHeld(false);
                Loader::get()->queueInMainThread([self = Ref(this)] { self->resetLevel(); });
                return true;
            case 'T': {
                float ts = std::strtof(line.c_str() + 1, nullptr);
                if (ts > 0.05f && ts <= 20.f) {
                    CCDirector::get()->getScheduler()->setTimeScale(ts);
                }
                return false;
            }
            default:
                return false;
        }
    }

    void postUpdate(float dt) {
        PlayLayer::postUpdate(dt);

        auto& srv = server();
        srv.acceptClient();
        if (!srv.connected()) return; // no agent attached: play normally

        if (!srv.send(buildState())) return;
        m_fields->frame++;

        // Lockstep: wait for the agent's decision before the next frame.
        std::string line;
        while (srv.connected()) {
            if (srv.readLine(line) != Read::Line) break; // timeout/closed: carry on
            if (handleCommand(line)) break;
        }
    }
};
