// Included in receiver.cpp after the credential helpers.
std::wstring linkSerial(const PairingKey& id) {
    constexpr wchar_t hex[] = L"0123456789abcdef";
    std::wstring name = L"link-";
    for (const auto c : id) {
        name += hex[c >> 4];
        name += hex[c & 15];
    }
    return name;
}

bool privateAddress(uint32_t networkOrder) {
    auto ip = ntohl(networkOrder);
    return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8;
}

struct Probe {
    SOCKET socket = INVALID_SOCKET;
    uint32_t local, mask, index;
    ~Probe() { if (socket != INVALID_SOCKET) closesocket(socket); }
};

DeviceList discoverLocal(const std::wstring& manual) {
    DeviceList list;
    list.entries = pairedDevices();
    std::array<uint8_t, 36> query{'U','C','0','9'};
    auto nonce = randomBytes();
    std::copy(nonce.begin(), nonce.end(), query.begin() + 4);
    std::map<PairingKey, size_t> known;
    for (size_t i = 0; i < list.entries.size(); ++i) {
        try {
            const auto key = readPairing(credentialName(list.entries[i].serial));
            known.emplace(signChallenge(key, query), i);
        } catch (const Error&) {}
    }
    IN_ADDR target{};
    if (!manual.empty() && (InetPtonW(AF_INET, manual.c_str(), &target) != 1 || !privateAddress(target.S_un.S_addr))) {
        list.notice = L"Androidに表示されたローカルIPv4を入力してください。";
        return list;
    }
    ULONG size = 16384;
    std::vector<uint8_t> memory(size);
    auto adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(memory.data());
    ULONG rc = GetAdaptersAddresses(AF_INET, 0, nullptr, adapters, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        memory.resize(size);
        adapters = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(memory.data());
        rc = GetAdaptersAddresses(AF_INET, 0, nullptr, adapters, &size);
    }
    if (rc != NO_ERROR) return list;
    std::deque<Probe> probes;
    std::vector<WSAPOLLFD> events;
    for (auto adapter = adapters; adapter; adapter = adapter->Next) {
        if (adapter->OperStatus != IfOperStatusUp ||
            (adapter->IfType != IF_TYPE_ETHERNET_CSMACD && adapter->IfType != IF_TYPE_IEEE80211)) continue;
        MIB_IF_ROW2 row{};
        row.InterfaceIndex = adapter->IfIndex;
        if (GetIfEntry2(&row) != NO_ERROR ||
            (!row.InterfaceAndOperStatusFlags.HardwareInterface && manual.empty())) continue;
        for (auto ua = adapter->FirstUnicastAddress; ua; ua = ua->Next) {
            auto local = *reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            const uint32_t ip = local.sin_addr.s_addr;
            const unsigned prefix = ua->OnLinkPrefixLength;
            if (!privateAddress(ip) || prefix < 8 || prefix > 30) continue;
            const uint32_t mask = htonl(0xffffffffu << (32 - prefix));
            if (!manual.empty() && ((ip ^ target.S_un.S_addr) & mask)) continue;
            auto& probe = probes.emplace_back();
            probe.local = ip;
            probe.mask = mask;
            probe.index = adapter->IfIndex;
            auto s = probe.socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s == INVALID_SOCKET) continue;
            BOOL enabled = TRUE;
            DWORD index = htonl(probe.index);
            local.sin_port = 0;
            if (setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<char*>(&enabled), sizeof(enabled)) ||
                setsockopt(s, IPPROTO_IP, IP_UNICAST_IF, reinterpret_cast<char*>(&index), sizeof(index)) ||
                bind(s, reinterpret_cast<sockaddr*>(&local), sizeof(local))) continue;
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(37172);
            dst.sin_addr.s_addr = manual.empty() ? (ip | ~mask) : target.S_un.S_addr;
            if (sendto(s, reinterpret_cast<char*>(query.data()), static_cast<int>(query.size()), 0,
                       reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) == SOCKET_ERROR) continue;
            events.push_back({s, POLLRDNORM, 0});
        }
    }
    if (events.empty()) {
        list.notice = manual.empty() ? L"Wi-FiまたはUSBテザリングの接続を確認してください。" :
            L"同じネットワークに接続し、IPを確認してください。";
        return list;
    }
    auto until = Clock::now() + 480ms;
    bool found = false;
    while (!events.empty() && Clock::now() < until && list.entries.size() < known.size() + 32) {
        if (WSAPoll(events.data(), static_cast<ULONG>(events.size()), 70) < 0) break;
        for (auto& ev : events) {
            if (!(ev.revents & POLLRDNORM)) continue;
            std::array<uint8_t, 256> bytes{};
            sockaddr_in source{};
            int len = sizeof(source);
            auto n = recvfrom(ev.fd, reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0,
                              reinterpret_cast<sockaddr*>(&source), &len);
            if (n < 69 || source.sin_port != htons(37172) || !std::equal(query.begin(), query.end(), bytes.begin())
                || bytes[36] > 3) continue;
            auto& probe = *std::ranges::find(probes, ev.fd, &Probe::socket);
            auto ip = source.sin_addr.s_addr;
            if (((ip ^ probe.local) & probe.mask) || ip == probe.local ||
                (!manual.empty() && ip != target.S_un.S_addr)) continue;
            PairingKey id{};
            std::copy_n(bytes.begin() + 37, id.size(), id.begin());
            bool paired = bytes[36] & 1;
            auto knownId = known.find(id);
            bool ours = paired && knownId != known.end();
            const auto serial = ours ? list.entries[knownId->second].serial :
                paired ? L"unavailable-" + std::to_wstring(ip) : linkSerial(id);
            auto it = std::ranges::find(list.entries, serial, &Device::serial);
            if (it == list.entries.end()) {
                std::wstring name = fromUtf8({reinterpret_cast<const char*>(bytes.data() + 69), size_t(n - 69)});
                std::erase_if(name, [](wchar_t c) { return !(iswalnum(c) || c == L'-' || c == L' ' || c == L'_'); });
                if (name.empty()) name = L"Android";
                list.entries.push_back({serial, name.substr(0, 32)});
                it = std::prev(list.entries.end());
            }
            it->usb = UsbState::connected;
            it->paired = ours;
            it->foreign = paired && !ours;
            it->peer = ip;
            it->local = probe.local;
            it->adapter = probe.index;
            it->tether = (bytes[36] & 2) != 0;
            found = true;
        }
    }
    if (!found) list.notice = manual.empty() ? L"AndroidでWi-FiかUSB共有を選び、配信を開始します。" :
        L"応答がありません。IPと接続先を確認してください。";
    return list;
}

void localAuth(Socket& socket, const PairingKey& token, uint8_t role) {
    const std::array<uint8_t, 5> request{'U','C','L','9',role};
    std::array<uint8_t, 65> material{role};
    std::ranges::copy(socket.certificate(), material.begin() + 1);
    const auto client = randomBytes();
    material[0] = static_cast<uint8_t>(role + 16);
    std::ranges::copy(client, material.begin() + 33);
    const auto expected = signChallenge(token, sha256(material));
    PairingKey proof{};
    material[0] = role;
    if (!socket.send(request) || !socket.send(client) || !socket.receive(proof) || proof != expected ||
        !socket.receive(std::span(material).last(32)) ||
        !socket.send(signChallenge(token, sha256(material))) || !receiveStatus(socket, accepted))
        throw Error{L"端末の登録を確認できませんでした。"};
}

void localPair(Socket& video, Socket& audio, const Device& device,
               const std::function<void(std::wstring)>& compare) {
    const auto target = credentialName(device.serial);
    PairingKey key{};
    if (device.paired) {
        key = readPairing(target);
        localAuth(video, key, 2);
    } else {
        if (device.foreign || device.serial != linkSerial(video.certificate()))
            throw Error{L"接続先が変わりました。一覧を更新してください。"};
        const std::array<uint8_t, 5> request{'U','C','L','9',1};
        const auto client = randomBytes();
        std::array<uint8_t, 96> material{};
        std::ranges::copy(video.certificate(), material.begin());
        std::ranges::copy(client, material.begin() + 32);
        if (!video.send(request) || !video.send(sha256(client)) ||
            !video.receive(std::span(material).last(32)) || !video.send(client))
            throw Error{L"登録を開始できませんでした。"};
        auto code = std::to_wstring(big32(sha256(material)) % 100000000u);
        compare(std::wstring(8 - code.size(), L'0') + code);
        video.receiveTimeout(63000);
        if (!receiveStatus(video, accepted) || !video.receive(key))
            throw Error{L"登録を中止しました。Androidで開始し直してください。"};
        video.receiveTimeout(3500);
        savePairing(target, key, device.name);
        if (!video.send({&accepted, 1}) || !receiveStatus(video, accepted))
            throw Error{L"登録の保存に失敗しました。"};
    }
    audio.connect(37174, device);
    if (audio.certificate() != video.certificate()) throw Error{L"接続先が一致しません。"};
    localAuth(audio, key, 3);
}
