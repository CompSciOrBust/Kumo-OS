// ENA queue and register layouts follow the public Amazon ENA interface definitions.
// https://github.com/amzn/amzn-drivers
#include <kumo/pci.hpp>
#include "../bsd_drivers.hpp"
#include "../../bsd_log.hpp"
#include "../../netdev/bsd_net_device_registry.hpp"

namespace kumo::horizon::hznet::drivers::ena {

    namespace {

        constexpr u16 VendorId = 0x1d0f;
        constexpr u16 DeviceIds[] = {0xec20, 0xec21, 0x0ec2, 0x1ec2};
        constexpr u32 AdminDepth = 32;
        constexpr u32 Depth = 64;
        constexpr size_t BufferSize = 2048;
        constexpr size_t FrameHeaderSize = 14;
        constexpr size_t MinFrameSize = 60;

        enum Register : u32 {
            Capabilities = 0x08,
            AdminBase = 0x10,
            AdminCompletionBase = 0x20,
            AdminDoorbell = 0x2c,
            EventCapabilities = 0x34,
            EventBase = 0x38,
            EventHead = 0x40,
            InterruptMask = 0x4c,
            Control = 0x54,
            Status = 0x58,
            RegisterReadRequest = 0x5c,
            RegisterReadResponseBase = 0x60,
        };

        constexpr u32 Ready = 1u << 0;
        constexpr u32 Resetting = 1u << 3;
        constexpr u32 Fatal = 1u << 5;
        constexpr u8 RxSingleBuffer = (1u << 2) | (1u << 3) | (1u << 4);
        constexpr u32 RegisterReadFailed = 0xffffffff;
        constexpr u64 RegisterReadTimeoutMs = 200;
        constexpr u32 First = 1u << 26;
        constexpr u32 Last = 1u << 27;
        constexpr u32 TxCompletionRequested = 1u << 28;

        enum Opcode : u8 { CreateSq = 1, CreateCq = 3, GetFeature = 8, SetFeature = 9 };
        enum Feature : u8 { DeviceAttributes = 1, Mtu = 14, EventConfig = 26, HostAttributes = 28 };
        enum Direction : u8 { Tx = 1, Rx = 2 };

        struct AdminEntry {
            u32 words[16];

            void SetAddress(size_t word, u64 address) {
                words[word] = static_cast<u32>(address);
                words[word + 1] = static_cast<u32>(address >> 32);
            }
        };

        struct TxDescriptor { u32 length_control, request, address_low, address_high; };
        struct RxDescriptor { u16 length; u8 reserved, control; u16 request, reserved2; u64 address; };
        struct TxCompletion { u16 request; u8 status, flags; u16 queue, head; };
        struct RxCompletion { u32 status; u16 length, request; u32 hash; u16 queue; u8 offset, reserved; };

        struct RegisterResponse { u16 request, offset; u32 value; };

        struct HostInfo {
            u32 os_type;
            char distribution[128];
            u32 distribution_version;
            char kernel[32];
            u32 kernel_version, driver_version, features[2];
            u16 spec_version, bdf, cpu_count, reserved;
            u32 driver_features;
        };

        static_assert(sizeof(AdminEntry) == 64 && sizeof(TxDescriptor) == 16 && sizeof(RxDescriptor) == 16);
        static_assert(sizeof(TxCompletion) == 8 && sizeof(RxCompletion) == 16 && sizeof(RegisterResponse) == 8);
        static_assert(offsetof(HostInfo, spec_version) == 184 && sizeof(HostInfo) == 196);
        static_assert(kumo::dma::PageSize == 2 * BufferSize);

        void DmaBarrier() { __asm__ __volatile__("dmb sy" ::: "memory"); }

        template<typename T>
        T ReadShared(const T &value) { return *static_cast<const volatile T *>(&value); }

        constexpr u32 Phase(u32 counter, u32 depth) { return 1u ^ ((counter / depth) & 1u); }

        template<typename Predicate>
        bool WaitFor(u64 milliseconds, Predicate done) {
            const u64 start = ::armGetSystemTick();
            const u64 timeout = milliseconds * ::armGetSystemTickFreq() / 1000;
            do {
                if (done()) {
                    return true;
                }
                ::svcSleepThread(1'000'000);
            } while (::armGetSystemTick() - start < timeout);
            return done();
        }

        struct Queue {
            kumo::dma::Buffer submission, completion, buffers[Depth / 2];
            u32 tail, head, submission_doorbell, completion_doorbell;

            u8 *Data(u16 id) const { return buffers[id / 2].At((id % 2) * BufferSize); }
            u64 Address(u16 id) const { return buffers[id / 2].PhysicalAt((id % 2) * BufferSize); }
        };

        class EnaDevice final : public netdev::INetDevice {
            private:
                uintptr_t m_bar{};
                size_t m_bar_size{};
                kumo::dma::Buffer m_admin{}, m_admin_completion{}, m_events{}, m_host{}, m_register_response{};
                u16 m_register_request{};
                u64 m_status_tick{};
                bool m_status_pending{};
                Queue m_tx{}, m_rx{};
                u32 m_admin_tail{}, m_mtu{};
                u64 m_dma_limit{};
                u64 m_reset_timeout{}, m_admin_timeout{};
                u8 m_mac[netdev::MacAddressSize]{};
                bool m_ready{};
                bool m_tx_busy[Depth]{};
                bool m_rx_posted[Depth]{};

                u32 ReadDirect(u32 reg) const { return *reinterpret_cast<const volatile u32 *>(m_bar + reg); }
                void RequestRegister(u32 reg);
                bool RegisterAvailable() const;
                u32 RegisterValue(u32 reg) const;
                u32 Read(u32 reg);
                bool CheckStatus();
                void Write(u32 reg, u32 value) { *reinterpret_cast<volatile u32 *>(m_bar + reg) = value; }
                bool IsDoorbell(u32 reg) const { return reg >= 0x6c && reg % 4 == 0 && reg <= m_bar_size - 4; }

                ::Result Reset();
                ::Result Configure(const kumo::pci::Location &location);
                ::Result Allocate(kumo::dma::Buffer &buffer, size_t size);
                void WriteBase(u32 reg, const kumo::dma::Buffer &buffer);
                ::Result Admin(Opcode opcode, AdminEntry &entry, bool allow_rejection = false);
                ::Result CreateQueue(Queue &queue, Direction direction, size_t completion_size);
                void PostReceive(u16 id);
                void ReclaimTransmit();
                void Stop(const char *reason);

            public:
                constexpr EnaDevice() = default;
                ::Result Initialize(const kumo::pci::DeviceInfo &device);
                const char *GetName() const override { return "ena0"; }
                void GetMacAddress(u8 *out) const override { std::memcpy(out, m_mac, sizeof(m_mac)); }
                u32 GetMtu() const override { return m_mtu; }
                bool IsLinkUp() override { return m_ready; }
                ::Result Send(const netdev::FramePiece *pieces, size_t count) override;
                int Poll(netdev::IFrameReceiver *receiver) override;
        };

        void EnaDevice::RequestRegister(u32 reg) {
            auto &response = *m_register_response.As<RegisterResponse>();
            ++m_register_request;
            response.request = static_cast<u16>(m_register_request - 1);
            DmaBarrier();
            Write(RegisterReadRequest, (reg << 16) | m_register_request);
        }

        bool EnaDevice::RegisterAvailable() const {
            return ReadShared(m_register_response.As<RegisterResponse>()->request) == m_register_request;
        }

        u32 EnaDevice::RegisterValue(u32 reg) const {
            DmaBarrier();
            const auto &response = *m_register_response.As<RegisterResponse>();
            return response.offset == reg ? response.value : RegisterReadFailed;
        }

        u32 EnaDevice::Read(u32 reg) {
            if (!m_register_response.IsValid()) {
                return ReadDirect(reg);
            }
            RequestRegister(reg);
            return WaitFor(RegisterReadTimeoutMs, [&] { return RegisterAvailable(); }) ? RegisterValue(reg) : RegisterReadFailed;
        }

        bool EnaDevice::CheckStatus() {
            constexpr u32 StatusMask = Ready | Resetting | Fatal;
            if (!m_register_response.IsValid()) {
                return (ReadDirect(Status) & StatusMask) == Ready;
            }
            const u64 now = ::armGetSystemTick();
            const u64 frequency = ::armGetSystemTickFreq();
            if (m_status_pending) {
                if (!RegisterAvailable()) {
                    return now - m_status_tick < RegisterReadTimeoutMs * frequency / 1000;
                }
                m_status_pending = false;
                return (RegisterValue(Status) & StatusMask) == Ready;
            }
            // Poll register responses across network ticks so a stalled device cannot block lwIP.
            if (now - m_status_tick >= frequency / 10) {
                RequestRegister(Status);
                m_status_tick = now;
                m_status_pending = true;
            }
            return true;
        }

        ::Result EnaDevice::Reset() {
            Write(Control, 1);
            if (m_register_response.IsValid()) {
                // Reset clears the response address.
                WriteBase(RegisterReadResponseBase, m_register_response);
            }
            KUMO_UNLESS(WaitFor(m_reset_timeout, [&] {
                const u32 status = Read(Status);
                return status != RegisterReadFailed && (status & Resetting) != 0;
            }), KERNELRESULT(TimedOut));
            Write(Control, 0);
            KUMO_UNLESS(WaitFor(m_reset_timeout, [&] { return (Read(Status) & (Ready | Resetting | Fatal)) == Ready; }), KERNELRESULT(TimedOut));
            KUMO_SUCCEED();
        }

        ::Result EnaDevice::Initialize(const kumo::pci::DeviceInfo &device) {
            const auto &location = device.location;
            KUMO_TRY(kumo::pci::MapBar(&m_bar, &m_bar_size, location, 0));
            KUMO_UNLESS(m_bar_size >= RegisterReadResponseBase + 2 * sizeof(u32), KERNELRESULT(InvalidSize));

            const u16 command = kumo::pci::ReadConfig16(location, kumo::pci::ConfigOffset_Command);
            constexpr u16 IntxDisable = 1u << 10;
            kumo::pci::WriteConfig16(location, kumo::pci::ConfigOffset_Command,
                                     command | IntxDisable | kumo::pci::Command_MemorySpace | kumo::pci::Command_BusMaster);
            // Revision bit 0 selects direct reads. Other devices return register values through DMA.
            const bool readless = (device.revision & 1u) == 0;
            const ::Result result = [&]() -> ::Result {
                if (readless) {
                    KUMO_TRY(GetDmaArena().Allocate(&m_register_response, sizeof(RegisterResponse)));
                    KUMO_UNLESS(m_register_response.physical_address < (1ull << 48), KERNELRESULT(InvalidAddress));
                    DmaBarrier();
                    WriteBase(RegisterReadResponseBase, m_register_response);
                }
                return Configure(location);
            }();
            if (R_FAILED(result)) {
                // Stop DMA even if a reset or admin command failed.
                kumo::pci::WriteConfig16(location, kumo::pci::ConfigOffset_Command,
                                         command & ~kumo::pci::Command_BusMaster);
                Log("[bsdsockets] %s: initialization failed (rc 0x%x)\n", GetName(), result);
            }
            return result;
        }

        ::Result EnaDevice::Allocate(kumo::dma::Buffer &buffer, size_t size) {
            KUMO_TRY(GetDmaArena().Allocate(&buffer, size));
            KUMO_UNLESS(buffer.physical_address < m_dma_limit && size <= m_dma_limit - buffer.physical_address,
                        KERNELRESULT(InvalidAddress));
            KUMO_SUCCEED();
        }

        void EnaDevice::WriteBase(u32 reg, const kumo::dma::Buffer &buffer) {
            Write(reg, static_cast<u32>(buffer.physical_address));
            Write(reg + 4, static_cast<u32>(buffer.physical_address >> 32));
        }

        ::Result EnaDevice::Admin(Opcode opcode, AdminEntry &entry, bool allow_rejection) {
            const u32 slot = m_admin_tail % AdminDepth;
            const u32 phase = Phase(m_admin_tail, AdminDepth);
            entry.words[0] = slot | (static_cast<u32>(opcode) << 16) | (phase << 24);
            m_admin.As<AdminEntry>()[slot] = entry;
            DmaBarrier();
            Write(AdminDoorbell, ++m_admin_tail);

            const AdminEntry &completion = m_admin_completion.As<AdminEntry>()[slot];
            if (!WaitFor(m_admin_timeout, [&] { return ((ReadShared(completion.words[0]) >> 24) & 1u) == phase; })) {
                Log("[bsdsockets] %s: admin opcode %u timed out\n", GetName(), opcode);
                KUMO_THROW(KERNELRESULT(TimedOut));
            }
            DmaBarrier();
            entry = completion;
            KUMO_UNLESS((entry.words[0] & 0xfffu) == slot, KERNELRESULT(InvalidState));
            const u32 status = (entry.words[0] >> 16) & 0xff;
            if (status != 0) {
                Log("[bsdsockets] %s: admin opcode %u returned status %u\n", GetName(), opcode, status);
                KUMO_UNLESS(allow_rejection, KERNELRESULT(InvalidState));
            }
            KUMO_SUCCEED();
        }

        ::Result EnaDevice::CreateQueue(Queue &queue, Direction direction, size_t completion_size) {
            KUMO_TRY(Allocate(queue.submission, Depth * sizeof(TxDescriptor)));
            KUMO_TRY(Allocate(queue.completion, Depth * completion_size));
            for (auto &page : queue.buffers) {
                KUMO_TRY(Allocate(page, kumo::dma::PageSize));
            }

            AdminEntry entry{};
            entry.words[1] = (Depth << 16) | (static_cast<u32>(completion_size / 4) << 8);
            entry.words[2] = 0xffffffff; // No MSI-X vector. The completion queue is polled.
            entry.SetAddress(3, queue.completion.physical_address);
            KUMO_TRY(Admin(CreateCq, entry));
            const u16 cq_index = static_cast<u16>(entry.words[2]);
            KUMO_UNLESS((entry.words[2] >> 16) == Depth, KERNELRESULT(InvalidSize));
            queue.completion_doorbell = entry.words[4];
            KUMO_UNLESS(queue.completion_doorbell == 0 || IsDoorbell(queue.completion_doorbell), KERNELRESULT(InvalidAddress));

            entry = {};
            // Host placement, completion for every descriptor, and physically contiguous ring.
            entry.words[1] = (static_cast<u32>(direction) << 5) | (1u << 16) | (1u << 24);
            entry.words[2] = cq_index | (Depth << 16);
            entry.SetAddress(3, queue.submission.physical_address);
            KUMO_TRY(Admin(CreateSq, entry));
            queue.submission_doorbell = entry.words[3];
            KUMO_UNLESS(IsDoorbell(queue.submission_doorbell), KERNELRESULT(InvalidAddress));
            KUMO_SUCCEED();
        }

        ::Result EnaDevice::Configure(const kumo::pci::Location &location) {
            const u32 status = Read(Status);
            const u32 caps = Read(Capabilities);
            KUMO_UNLESS(status != RegisterReadFailed && caps != RegisterReadFailed, KERNELRESULT(TimedOut));
            KUMO_UNLESS((status & Ready) != 0, KERNELRESULT(InvalidState));
            const u32 dma_bits = std::min<u32>((caps >> 8) & 0xff, 48);
            KUMO_UNLESS(dma_bits >= 32, KERNELRESULT(InvalidState));
            m_dma_limit = 1ull << dma_bits;
            m_reset_timeout = std::max<u32>((caps >> 1) & 0x1f, 10) * 100;
            const u32 admin_units = (caps >> 16) & 0xf;
            m_admin_timeout = admin_units == 0 ? 5000 : 100 * admin_units;
            KUMO_TRY(Reset());

            KUMO_TRY(Allocate(m_admin, AdminDepth * sizeof(AdminEntry)));
            KUMO_TRY(Allocate(m_admin_completion, AdminDepth * sizeof(AdminEntry)));
            KUMO_TRY(Allocate(m_events, AdminDepth * sizeof(AdminEntry)));
            KUMO_TRY(Allocate(m_host, kumo::dma::PageSize));
            DmaBarrier();
            Write(InterruptMask, 1);
            WriteBase(AdminCompletionBase, m_admin_completion);
            Write(AdminCompletionBase + 8, AdminDepth | (sizeof(AdminEntry) << 16));
            WriteBase(AdminBase, m_admin);
            Write(AdminBase + 8, AdminDepth | (sizeof(AdminEntry) << 16));
            WriteBase(EventBase, m_events);
            Write(EventCapabilities, AdminDepth | (sizeof(AdminEntry) << 16));

            AdminEntry entry{};
            entry.words[4] = DeviceAttributes << 8;
            KUMO_TRY(Admin(GetFeature, entry));
            const u32 features = entry.words[4];
            std::memcpy(m_mac, &entry.words[8], sizeof(m_mac));
            m_mtu = std::min<u32>(1500, entry.words[10]);
            KUMO_UNLESS(m_mtu >= 68, KERNELRESULT(InvalidSize));

            if ((features & (1u << HostAttributes)) != 0) {
                // ENA has no Horizon OS code. Fill only the fields common to all guests.
                auto &host = *m_host.As<HostInfo>();
                constexpr char OsName[] = "HorizonUEFI";
                std::memcpy(host.distribution, OsName, sizeof(OsName));
                host.driver_version = 1;
                host.spec_version = 0x0200;
                host.bdf = (location.bus << 8) | (location.device << 3) | location.function;
                host.cpu_count = 1;
                entry = {};
                entry.words[4] = HostAttributes << 8;
                entry.SetAddress(5, m_host.physical_address);
                // Host identification is advisory. A rejected command still completes the queue entry.
                constexpr bool AllowHostRejection = true;
                KUMO_TRY(Admin(SetFeature, entry, AllowHostRejection));
            }

            if ((features & (1u << EventConfig)) != 0) {
                entry = {};
                entry.words[4] = EventConfig << 8;
                // No events requested. Device health is checked directly in Poll.
                KUMO_TRY(Admin(SetFeature, entry));
            }
            Write(EventHead, AdminDepth);

            KUMO_TRY(CreateQueue(m_tx, Tx, sizeof(TxCompletion)));
            KUMO_TRY(CreateQueue(m_rx, Rx, sizeof(RxCompletion)));

            if ((features & (1u << Mtu)) != 0) {
                entry = {};
                entry.words[4] = Mtu << 8;
                entry.words[5] = m_mtu;
                KUMO_TRY(Admin(SetFeature, entry));
            }

            for (u16 id = 0; id < Depth - 1; ++id) {
                PostReceive(id);
            }
            DmaBarrier();
            Write(m_rx.submission_doorbell, m_rx.tail);
            m_ready = true;
            KUMO_SUCCEED();
        }

        void EnaDevice::PostReceive(u16 id) {
            auto &descriptor = m_rx.submission.As<RxDescriptor>()[m_rx.tail % Depth];
            descriptor = {
                .length = BufferSize,
                .reserved = 0,
                .control = static_cast<u8>(RxSingleBuffer | Phase(m_rx.tail, Depth)),
                .request = id,
                .reserved2 = 0,
                .address = m_rx.Address(id),
            };
            m_rx_posted[id] = true;
            ++m_rx.tail;
        }

        void EnaDevice::Stop(const char *reason) {
            m_ready = false;
            Log("[bsdsockets] %s: %s\n", GetName(), reason);
        }

        void EnaDevice::ReclaimTransmit() {
            const u32 start = m_tx.head;
            while (m_tx.head - start < Depth) {
                const auto &completion = m_tx.completion.As<TxCompletion>()[m_tx.head % Depth];
                if ((ReadShared(completion.flags) & 1u) != Phase(m_tx.head, Depth)) {
                    break;
                }
                DmaBarrier();
                const u16 id = completion.request;
                if (id >= Depth || !m_tx_busy[id]) {
                    Stop("invalid transmit completion");
                    break;
                }
                m_tx_busy[id] = false;
                ++m_tx.head;
            }
            if (m_tx.head != start && m_tx.completion_doorbell != 0) {
                DmaBarrier();
                Write(m_tx.completion_doorbell, m_tx.head);
            }
        }

        ::Result EnaDevice::Send(const netdev::FramePiece *pieces, size_t count) {
            KUMO_UNLESS(m_ready, KERNELRESULT(InvalidState));
            const size_t size = netdev::GetFrameSize(pieces, count);
            KUMO_UNLESS(size >= FrameHeaderSize && size <= netdev::MaxFrameSize, KERNELRESULT(InvalidSize));
            ReclaimTransmit();
            KUMO_UNLESS(m_ready, KERNELRESULT(InvalidState));
            KUMO_UNLESS(m_tx.tail - m_tx.head < Depth - 1, KERNELRESULT(ResourceExhausted));

            const u16 id = m_tx.tail % Depth;
            KUMO_UNLESS(!m_tx_busy[id], KERNELRESULT(ResourceExhausted));
            u8 *data = m_tx.Data(id);
            netdev::CopyFrame(data, pieces, count);
            const size_t length = std::max(size, MinFrameSize);
            std::memset(data + size, 0, length - size);
            const u64 address = m_tx.Address(id);
            m_tx.submission.As<TxDescriptor>()[id] = {
                .length_control = static_cast<u32>(length) | (Phase(m_tx.tail, Depth) << 24) | First | Last | TxCompletionRequested,
                .request = static_cast<u32>(id) << 22,
                .address_low = static_cast<u32>(address),
                .address_high = static_cast<u32>(address >> 32),
            };
            m_tx_busy[id] = true;
            DmaBarrier();
            Write(m_tx.submission_doorbell, ++m_tx.tail);
            KUMO_SUCCEED();
        }

        int EnaDevice::Poll(netdev::IFrameReceiver *receiver) {
            if (!m_ready) {
                return 0;
            }
            if (!CheckStatus()) {
                Stop("device stopped");
                return 0;
            }
            ReclaimTransmit();
            if (!m_ready) {
                return 0;
            }

            int delivered = 0;
            const u32 start = m_rx.head;
            while (m_rx.head - start < Depth) {
                const auto &completion = m_rx.completion.As<RxCompletion>()[m_rx.head % Depth];
                const u32 status = ReadShared(completion.status);
                if (((status >> 24) & 1u) != Phase(m_rx.head, Depth)) {
                    break;
                }
                DmaBarrier();
                ++m_rx.head;
                const u16 id = completion.request;
                if (id >= Depth || !m_rx_posted[id]) {
                    Stop("invalid receive completion");
                    return delivered;
                }
                m_rx_posted[id] = false;
                const size_t length = completion.length;
                const size_t offset = completion.offset;
                if ((status & (First | Last)) == (First | Last) && length >= FrameHeaderSize &&
                    length <= netdev::MaxFrameSize && offset + length <= BufferSize) {
                    receiver->OnFrameReceived(m_rx.Data(id) + offset, length);
                    ++delivered;
                }
                PostReceive(id);
            }
            if (m_rx.head != start) {
                DmaBarrier();
                if (m_rx.completion_doorbell != 0) {
                    Write(m_rx.completion_doorbell, m_rx.head);
                }
                Write(m_rx.submission_doorbell, m_rx.tail);
            }
            return delivered;
        }

        constinit EnaDevice g_device;

    }

    ::Result Probe() {
        for (const u16 id : DeviceIds) {
            kumo::pci::DeviceInfo device;
            if (kumo::pci::FindDeviceById(&device, VendorId, id, 0)) {
                KUMO_TRY(g_device.Initialize(device));
                return netdev::RegisterNetDevice(&g_device);
            }
        }
        KUMO_SUCCEED();
    }

}
