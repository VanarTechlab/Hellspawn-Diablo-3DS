// HS3DS-UDS: conector "3DS local" (multijugador 3DS a 3DS sin router) para base_protocol.
//
// Es el conector "DSi local" de Hellspawn DSi (protocol_nds.cpp) con la radio cambiada:
//  - en vez de las tramas CMD/REPLY de la DS se usa UDS, la red local de la 3DS (como en Golden
//    Balloon 3DS: udsCreateNetwork / udsScanBeacons / udsConnectNetwork / udsSendTo / udsPullPacket)
//  - 4 jugadores: 1 anfitrion + hasta 3 clientes. Lo de un cliente a otro lo reenvia el anfitrion.
// Encima va la misma capa fiable y ordenada de la DSi: numero de secuencia, acuse acumulado,
// reenvio, troceo, sesion (para detectar reinicios) y unos segundos de gracia si se cae el enlace.
#include "dvlnet/protocol_uds.h"

#include <3ds.h>

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>

#ifndef HS3DS_RED_LOG
#define HS3DS_RED_LOG 0 /* HS3DS-V106LOG + HS3DS-RED2 (APAGAR antes de publicar) | 1 = registro en sdmc:/3ds/devilutionx/red_anfitrion.txt / red_invitado.txt */
#endif

namespace devilution {
bool HsIsOld(); /* HS3DS-RED1a (dx.cpp) */
}

namespace devilution::net {

namespace {

constexpr u32 CommId = 0x48535033; // "HSP3": solo se ven partidas de Hellspawn 3DS
constexpr char Pass[] = "hellspawn3ds-red-v1";
constexpr u8 Channel = 1;
constexpr u8 MaxNodes = 4; // 4 jugadores (anfitrion incluido)
constexpr size_t PktSize = 1024;
constexpr size_t HeaderSize = 10;
constexpr size_t FragPayload = PktSize - HeaderSize;
constexpr size_t MaxInFlight = 32; // fragmentos sin acuse como mucho
constexpr uint32_t ResendMs = 200; /* HS3DS-RED5 (antes 120) */
constexpr uint32_t KeepAliveMs = 100; // trama vacia (con acuse y sesion) si no hay nada que mandar
constexpr uint32_t ScanEveryMs = 1500;
constexpr uint32_t StatusEveryMs = 250;
constexpr int NumIds = 17; // 0..16 (1 = anfitrion, 2.. = cliente con su NetworkNodeID)

enum : uint8_t {
	KindIdle = 'N',
	KindData = 'D',
	KindAck = 'A',
	KindOob = 'O',
};

uint32_t NowMs()
{
	return static_cast<uint32_t>(svcGetSystemTick() / (SYSCLOCK_ARM11 / 1000));
}

// ---- registro ----
int LogLines = 0;
std::string LogBuf;
bool LogStarted = false;
bool LogHost = false;
void NetLog(const char *fmt, ...)
{
	if (!HS3DS_RED_LOG || LogLines >= 2000 || LogBuf.size() > 16384)
		return;
	char line[200];
	int n = std::snprintf(line, sizeof(line), "%8u ", static_cast<unsigned>(NowMs()));
	va_list ap;
	va_start(ap, fmt);
	if (n > 0 && n < static_cast<int>(sizeof(line)))
		std::vsnprintf(line + n, sizeof(line) - n, fmt, ap);
	va_end(ap);
	LogBuf += line;
	LogBuf += '\n';
	LogLines++;
}
void FlushLog()
{
	if (!HS3DS_RED_LOG || LogBuf.empty())
		return;
	FILE *f = std::fopen(LogHost ? "sdmc:/3ds/devilutionx/red_anfitrion.txt" : "sdmc:/3ds/devilutionx/red_invitado.txt", LogStarted ? "a" : "w");
	if (f == nullptr)
		return;
	LogStarted = true;
	std::fwrite(LogBuf.data(), 1, LogBuf.size(), f);
	std::fclose(f);
	LogBuf.clear();
}
uint32_t StatTx = 0, StatRx = 0, StatTxErr = 0;

// ---- estado por companero ----
struct Frag {
	uint16_t seq;
	bool sent;
	uint32_t sentAt;
	buffer_t bytes;
};

struct Peer {
	bool active = false;
	uint16_t txNext = 0;
	std::deque<Frag> txq; // fragmentos sin acuse, en orden
	std::deque<buffer_t> oobq;
	uint16_t rxExpected = 0;
	bool needAck = false;
	buffer_t pending; // flujo de salida aun sin trocear: [largo 2 bytes][ruta][mensaje]...
	buffer_t stream;  // flujo de entrada en orden, aun sin separar en mensajes
	uint16_t remoteTok = 0; // sesion del otro lado (cambia si reinicia la conexion)
};

enum class Role : uint8_t { None, Host, Client };
enum class ClientState : uint8_t { Init, Scan, Connected };
enum class HostState : uint8_t { Init, Ready };

int UdsState = -1; // -1 sin iniciar, 0 fallo, 1 listo
bool Bound = false; // hay red creada o unida (y contexto atado)
udsBindContext Ctx;
Role CurRole = Role::None;
ClientState CState = ClientState::Init;
HostState HState = HostState::Init;
uint16_t LastMask = 0; // nodos conectados (bit0 = anfitrion, bit1 = nodo 2...)
uint32_t LastScanMs = 0, LastStatusMs = 0, HostRetryMs = 0;
std::array<Peer, NumIds> Peers;
std::array<uint32_t, NumIds> LastSentMs {};
std::deque<std::pair<uint8_t, buffer_t>> Delivered; // mensajes completos (fiables)
std::deque<std::pair<uint8_t, buffer_t>> OobQueue;  // fuera de banda recibidos
std::deque<uint8_t> DisconnectQueue;
bool InService = false;
uint16_t MyTok = 0;                    // nuestra sesion (nueva en cada SetRole)
std::array<bool, NumIds> AwaitDrop {}; // esperando a que el juego procese la desconexion
uint32_t LogMsgIn = 0, LogMsgOut = 0, LogReq = 0, LogRelay = 0;
alignas(8) uint8_t ScanBuf[0x4000];
alignas(8) uint8_t RxBuf[PktSize + 64];

bool SeqLess(uint16_t a, uint16_t b)
{
	return static_cast<int16_t>(a - b) < 0;
}

void ResetPeer(uint8_t id)
{
	Peers[id] = Peer {};
}

void ActivatePeer(uint8_t id)
{
	ResetPeer(id);
	Peers[id].active = true;
}

// Cada mensaje del flujo lleva 1 byte de ruta justo despues del largo:
//  cliente -> anfitrion: id del destino final (1 = el propio anfitrion, 2.. = otro cliente)
//  anfitrion -> cliente: id del origen (1 = el anfitrion, 2.. = otro cliente)
//                        RouteGone|id = "el cliente id se ha desconectado" (sin datos)
constexpr uint8_t RouteGone = 0x80;
void QueueRouted(uint8_t id, uint8_t route, const uint8_t *data, size_t n)
{
	Peer &p = Peers[id];
	const size_t L = std::min<size_t>(n, 0xFFFE);
	p.pending.push_back(static_cast<uint8_t>((L + 1) & 0xFF));
	p.pending.push_back(static_cast<uint8_t>((L + 1) >> 8));
	p.pending.push_back(route);
	if (L != 0)
		p.pending.insert(p.pending.end(), data, data + L);
}

// Si se cae el enlace, el estado del companero se conserva unos segundos por si vuelve
constexpr uint32_t GraceMs = 15000;
std::array<uint32_t, NumIds> LostAt {};
void DropPeer(uint8_t id);
void SoftLose(uint8_t id)
{
	if (Peers[id].active && LostAt[id] == 0) {
		LostAt[id] = NowMs() | 1;
		NetLog("enlace con %u perdido: se espera %u s a que vuelva", id, static_cast<unsigned>(GraceMs / 1000));
	}
}
void CheckGrace()
{
	const uint32_t now = NowMs();
	for (uint8_t id = 1; id < NumIds; id++) {
		if (LostAt[id] != 0 && now - LostAt[id] > GraceMs) {
			NetLog("companero %u no volvio: desconectado", id);
			LostAt[id] = 0;
			DropPeer(id);
		}
	}
}

void DropPeer(uint8_t id)
{
	if (!Peers[id].active)
		return;
	ResetPeer(id);
	DisconnectQueue.push_back(id);
	if (CurRole == Role::Host) { // avisar a los demas clientes
		for (uint8_t o = 2; o < NumIds; o++)
			if (o != id && Peers[o].active)
				QueueRouted(o, static_cast<uint8_t>(RouteGone | id), nullptr, 0);
	}
}

/** Elige lo siguiente que hay que mandar a "id" y lo escribe en f (cabecera + datos). Devuelve el tamano. */
size_t BuildFrame(uint8_t id, std::array<uint8_t, PktSize> &f)
{
	Peer &p = Peers[id];
	const uint32_t now = NowMs();
	uint8_t kind = KindIdle;
	uint16_t seq = 0;
	const buffer_t *payload = nullptr;
	buffer_t oob;
	if (p.active && !p.oobq.empty()) {
		oob = std::move(p.oobq.front());
		p.oobq.pop_front();
		kind = KindOob;
		payload = &oob;
	} else if (p.active) {
		for (Frag &fr : p.txq) {
			if (!fr.sent || now - fr.sentAt >= ResendMs) {
				fr.sent = true;
				fr.sentAt = now;
				kind = KindData;
				seq = fr.seq;
				payload = &fr.bytes;
				break;
			}
		}
		// trozo nuevo del flujo: varios mensajes pequenos viajan juntos en una trama
		if (kind == KindIdle && !p.pending.empty() && p.txq.size() < MaxInFlight) {
			const size_t n = std::min(FragPayload, p.pending.size());
			Frag fr;
			fr.seq = p.txNext++;
			fr.sent = true;
			fr.sentAt = now;
			fr.bytes.assign(p.pending.begin(), p.pending.begin() + n);
			p.pending.erase(p.pending.begin(), p.pending.begin() + n);
			p.txq.push_back(std::move(fr));
			kind = KindData;
			seq = p.txq.back().seq;
			payload = &p.txq.back().bytes;
		}
		if (kind == KindIdle && p.needAck)
			kind = KindAck;
	}
	f[0] = kind;
	f[1] = 0;
	f[2] = static_cast<uint8_t>(seq & 0xFF);
	f[3] = static_cast<uint8_t>(seq >> 8);
	f[4] = static_cast<uint8_t>(p.rxExpected & 0xFF);
	f[5] = static_cast<uint8_t>(p.rxExpected >> 8);
	f[6] = static_cast<uint8_t>(MyTok & 0xFF);
	f[7] = static_cast<uint8_t>(MyTok >> 8);
	f[8] = static_cast<uint8_t>(p.remoteTok & 0xFF); // la sesion del otro lado que conocemos
	f[9] = static_cast<uint8_t>(p.remoteTok >> 8);
	size_t len = HeaderSize;
	if (payload != nullptr) {
		const size_t n = std::min(payload->size(), FragPayload);
		std::memcpy(f.data() + HeaderSize, payload->data(), n);
		len += n;
	}
	if (kind != KindIdle)
		p.needAck = false; // el acuse va dentro de toda trama
	return len;
}

/** Entrega un mensaje completo, o lo reenvia si es para otro cliente */
void RouteMessage(uint8_t from, uint8_t route, const uint8_t *d, size_t n)
{
	if (CurRole == Role::Host) {
		if (route == 1) {
			Delivered.emplace_back(from, buffer_t(d, d + n));
		} else if (route >= 2 && route < NumIds && route != from && Peers[route].active) {
			if (++LogRelay <= 20 || LogRelay % 200 == 0)
				NetLog("(r%u) reenvio %u -> %u (%u bytes)", static_cast<unsigned>(LogRelay), from, route, static_cast<unsigned>(n));
			QueueRouted(route, from, d, n);
		}
		return;
	}
	if ((route & RouteGone) != 0) {
		const uint8_t gone = route & 0x7F;
		if (gone >= 2 && gone < NumIds) {
			NetLog("el anfitrion avisa: el cliente %u se desconecto", gone);
			DisconnectQueue.push_back(gone);
		}
		return;
	}
	if (route >= 1 && route < NumIds)
		Delivered.emplace_back(route, buffer_t(d, d + n));
}

void HandleFrame(uint8_t from, const uint8_t *d, size_t len)
{
	if (len < HeaderSize || from == 0 || from >= NumIds)
		return;
	if (CurRole == Role::Client && from != 1)
		return; // el cliente solo habla con el anfitrion
	if (AwaitDrop[from])
		return; // el otro lado reinicio; se ignora hasta que el juego procese la desconexion
	const uint16_t tok = static_cast<uint16_t>(d[6] | (d[7] << 8));
	Peer &p = Peers[from];
	if (p.active && p.remoteTok != 0 && tok != p.remoteTok) {
		// el companero empezo una conexion nueva (salio y volvio a entrar): se empieza de cero
		NetLog("companero %u reinicio la conexion: se empieza de cero", from);
		LostAt[from] = 0;
		DropPeer(from);
		AwaitDrop[from] = true;
		return;
	}
	if (!p.active) {
		if (CurRole == Role::Host)
			ActivatePeer(from);
		else
			return;
	}
	if (LostAt[from] != 0) {
		NetLog("enlace con %u recuperado", from);
		LostAt[from] = 0;
	}
	if (p.remoteTok == 0)
		p.remoteTok = tok;
	// si el otro lado aun no conoce nuestra sesion actual, sus numeros son de una conexion
	// anterior: no se usan hasta que se ponga al dia (una ida y vuelta)
	const uint16_t echo = static_cast<uint16_t>(d[8] | (d[9] << 8));
	if (echo != MyTok) {
		p.needAck = true; // contestar pronto para que conozca nuestra sesion
		return;
	}
	const uint8_t kind = d[0];
	if (kind == KindIdle)
		return;
	StatRx++;
	const uint16_t seq = static_cast<uint16_t>(d[2] | (d[3] << 8));
	const uint16_t ack = static_cast<uint16_t>(d[4] | (d[5] << 8));
	// acuse acumulado: todo lo anterior a "ack" ha llegado
	while (!p.txq.empty() && SeqLess(p.txq.front().seq, ack))
		p.txq.pop_front();
	if (kind == KindOob) {
		OobQueue.emplace_back(from, buffer_t(d + HeaderSize, d + len));
		return;
	}
	if (kind != KindData)
		return;
	if (seq == p.rxExpected) {
		p.stream.insert(p.stream.end(), d + HeaderSize, d + len);
		size_t off = 0;
		while (p.stream.size() - off >= 2) {
			const size_t L = static_cast<size_t>(p.stream[off] | (p.stream[off + 1] << 8));
			if (p.stream.size() - off - 2 < L)
				break;
			if (++LogMsgIn <= 20 || LogMsgIn % 200 == 0)
				NetLog("(n%u) mensaje completo de %u (%u bytes)", static_cast<unsigned>(LogMsgIn), from, static_cast<unsigned>(L));
			if (L >= 1) // primer byte = ruta
				RouteMessage(from, p.stream[off + 2], p.stream.data() + off + 3, L - 1);
			off += 2 + L;
		}
		if (off != 0)
			p.stream.erase(p.stream.begin(), p.stream.begin() + off);
		p.rxExpected++;
	}
	p.needAck = true;
}

// ---- radio (UDS) ----
void EnsureUds()
{
	if (UdsState < 0) {
		UdsState = R_SUCCEEDED(udsInit(0x3000, nullptr)) ? 1 : 0;
		NetLog("UDS iniciada: %d", UdsState);
	}
}

void TearDown()
{
	if (!Bound)
		return;
	if (CurRole == Role::Host)
		udsDestroyNetwork();
	else
		udsDisconnectNetwork();
	udsUnbind(&Ctx);
	Bound = false;
	NetLog("red cerrada");
}

u64 TmSvc = 0, TmSend = 0, TmPull = 0, TmNow = 0; /* HS3DS-RED10: tiempos (ticks) */
uint32_t NmSend = 0, NmPull = 0;
void Transmit(uint8_t id, const uint8_t *f, size_t len)
{
	const u16 dst = CurRole == Role::Host ? static_cast<u16>(id) : static_cast<u16>(UDS_HOST_NETWORKNODEID);
	const u64 tmS0 = svcGetSystemTick(); /* HS3DS-RED10a */
	const Result r = udsSendTo(dst, Channel, UDS_SENDFLAG_Default, f, len);
	TmSend += svcGetSystemTick() - tmS0;
	NmSend++;
	if (UDS_CHECK_SENDTO_FATALERROR(r))
		StatTxErr++;
	else
		StatTx++;
	LastSentMs[id] = NowMs();
}

void ReceiveAll()
{
	if (!Bound)
		return;
	for (int k = 0; k < 64; k++) {
		size_t got = 0;
		u16 src = 0;
		const u64 tmP0 = svcGetSystemTick(); /* HS3DS-RED10b */
		const Result rp = udsPullPacket(&Ctx, RxBuf, sizeof(RxBuf), &got, &src);
		TmPull += svcGetSystemTick() - tmP0;
		NmPull++;
		if (R_FAILED(rp) || got == 0)
			break;
		if (src < NumIds)
			HandleFrame(static_cast<uint8_t>(src), RxBuf, std::min<size_t>(got, PktSize));
	}
}

void SendToPeer(uint8_t id)
{
	std::array<uint8_t, PktSize> f;
	const uint32_t now = NowMs();
	for (int k = 0; k < 8; k++) { // varias tramas por pasada si hay mucho que mandar
		const size_t len = BuildFrame(id, f);
		if (f[0] == KindIdle) {
			if (k == 0 && now - LastSentMs[id] >= KeepAliveMs)
				Transmit(id, f.data(), len); // trama vacia: mantiene la sesion y los acuses
			break;
		}
		Transmit(id, f.data(), len);
	}
}

void HostPollNodes()
{
	const uint32_t now = NowMs();
	if (now - LastStatusMs < StatusEveryMs)
		return;
	LastStatusMs = now;
	udsConnectionStatus st;
	if (R_FAILED(udsGetConnectionStatus(&st)))
		return;
	const uint16_t mask = st.node_bitmask;
	if (mask == LastMask)
		return;
	for (int bit = 1; bit < NumIds - 1; bit++) {
		const uint8_t id = static_cast<uint8_t>(bit + 1);
		const bool on = (mask & (1 << bit)) != 0;
		const bool before = (LastMask & (1 << bit)) != 0;
		if (on && !before) {
			if (Peers[id].active) {
				if (LostAt[id] != 0)
					NetLog("enlace con %u recuperado", id);
				LostAt[id] = 0; // vuelve el mismo companero, se sigue donde se estaba
			} else {
				ActivatePeer(id);
			}
		}
		if (!on && before)
			SoftLose(id);
	}
	NetLog("anfitrion: nodos 0x%04X (%u conectados)", mask, static_cast<unsigned>(st.total_nodes));
	LastMask = mask;
}

void HostStep()
{
	switch (HState) {
	case HostState::Init: {
		if (HostRetryMs != 0 && NowMs() - HostRetryMs < 1000)
			break;
		udsNetworkStruct net;
		udsGenerateDefaultNetworkStruct(&net, CommId, 0, MaxNodes);
		const Result r = udsCreateNetwork(&net, Pass, sizeof(Pass), &Ctx, Channel, UDS_DEFAULT_RECVBUFSIZE);
		if (R_FAILED(r)) {
			NetLog("anfitrion: no se pudo crear la red (%08lX), se reintenta", static_cast<unsigned long>(r));
			HostRetryMs = NowMs() | 1;
			break;
		}
		Bound = true;
		LastMask = 1;
		LastStatusMs = 0;
		NetLog("anfitrion: red creada (hasta %u consolas)", static_cast<unsigned>(MaxNodes));
		HState = HostState::Ready;
		break;
	}
	case HostState::Ready:
		HostPollNodes();
		break;
	}
}

void ClientStep()
{
	const uint32_t now = NowMs();
	switch (CState) {
	case ClientState::Init:
		LastScanMs = 0;
		CState = ClientState::Scan;
		break;
	case ClientState::Scan: {
		if (LastScanMs != 0 && now - LastScanMs < ScanEveryMs)
			break;
		LastScanMs = now | 1;
		udsNetworkScanInfo *nets = nullptr;
		size_t total = 0;
		std::memset(ScanBuf, 0, sizeof(ScanBuf));
		const Result r = udsScanBeacons(ScanBuf, sizeof(ScanBuf), &nets, &total, CommId, 0, nullptr, false);
		if (R_FAILED(r)) {
			NetLog("cliente: error al buscar (%08lX)", static_cast<unsigned long>(r));
		} else if (total > 0 && nets != nullptr) {
			// la primera partida con sitio libre
			size_t pick = total;
			for (size_t i = 0; i < total; i++) {
				if (nets[i].network.total_nodes < nets[i].network.max_nodes) {
					pick = i;
					break;
				}
			}
			NetLog("cliente: %u partidas vistas", static_cast<unsigned>(total));
			if (pick < total) {
				const Result c = udsConnectNetwork(&nets[pick].network, Pass, sizeof(Pass), &Ctx, UDS_BROADCAST_NETWORKNODEID,
				    UDSCONTYPE_Client, Channel, UDS_DEFAULT_RECVBUFSIZE);
				if (R_SUCCEEDED(c)) {
					Bound = true;
					NetLog("cliente: CONECTADO al anfitrion");
					if (Peers[1].active && LostAt[1] != 0) {
						NetLog("enlace con el anfitrion recuperado");
						LostAt[1] = 0;
					} else {
						ActivatePeer(1);
					}
					LastStatusMs = now;
					CState = ClientState::Connected;
				} else {
					NetLog("cliente: no se pudo unir (%08lX)", static_cast<unsigned long>(c));
				}
			}
		}
		if (nets != nullptr)
			std::free(nets);
		break;
	}
	case ClientState::Connected: {
		if (now - LastStatusMs < StatusEveryMs)
			break;
		LastStatusMs = now;
		udsConnectionStatus st;
		const bool ok = R_SUCCEEDED(udsGetConnectionStatus(&st)) && (st.node_bitmask & 1) != 0 && st.cur_NetworkNodeID != 0;
		static int fallos = 0; /* HS3DS-RED4: 3 consultas fallidas seguidas */
		if (ok) {
			fallos = 0;
		} else if (++fallos < 3) {
			break;
		} else {
			fallos = 0;
		}
		if (!ok) {
			NetLog("cliente: conexion perdida");
			SoftLose(1);
			udsDisconnectNetwork();
			udsUnbind(&Ctx);
			Bound = false;
			LastScanMs = 0;
			CState = ClientState::Scan;
		}
		break;
	}
	}
}

uint32_t StatSvc = 0; /* HS3DS-RED1: pasadas del servicio */
void Service()
{
	if (InService || CurRole == Role::None || UdsState != 1)
		return;
	{ /* HS3DS-RED1: en los modelos viejos, como mucho una pasada cada 10 ms */
		static uint32_t lastRun = 0;
		static int old = -1;
		if (old < 0)
			old = HsIsOld() ? 1 : 0;
		const uint32_t nowSvc = NowMs();
		if (old == 1 && lastRun != 0 && nowSvc - lastRun < 10)
			return;
		lastRun = nowSvc;
		StatSvc++;
	}
	const u64 tmV0 = svcGetSystemTick(); /* HS3DS-RED10c */
	InService = true;
	static uint32_t lastStat = 0;
	if (NowMs() - lastStat >= 30000) {
		lastStat = NowMs();
		NetLog("resumen: enviadas %u (errores %u) recibidas %u | pasadas %u", static_cast<unsigned>(StatTx), static_cast<unsigned>(StatTxErr),
		    static_cast<unsigned>(StatRx), static_cast<unsigned>(StatSvc)); /* HS3DS-RED1b */
		NetLog("tiempo (ms): servicio %u | radio enviar %u (%u veces) recibir %u (%u veces) | envio inmediato %u", /* HS3DS-RED10g */
		    static_cast<unsigned>(TmSvc / (SYSCLOCK_ARM11 / 1000)), static_cast<unsigned>(TmSend / (SYSCLOCK_ARM11 / 1000)),
		    static_cast<unsigned>(NmSend), static_cast<unsigned>(TmPull / (SYSCLOCK_ARM11 / 1000)), static_cast<unsigned>(NmPull),
		    static_cast<unsigned>(TmNow / (SYSCLOCK_ARM11 / 1000)));
	}
	if (CurRole == Role::Host)
		HostStep();
	else
		ClientStep();
	ReceiveAll();
	CheckGrace();
	if (CurRole == Role::Host && HState == HostState::Ready) {
		for (uint8_t id = 2; id < NumIds; id++)
			if (Peers[id].active && LostAt[id] == 0)
				SendToPeer(id);
	} else if (CurRole == Role::Client && CState == ClientState::Connected && Peers[1].active) {
		SendToPeer(1);
	}
	FlushLog();
	InService = false;
	TmSvc += svcGetSystemTick() - tmV0; /* HS3DS-RED10d */
}

void SetRole(Role r)
{
	if (CurRole == r)
		return;
	EnsureUds();
	if (r != Role::None)
		LogHost = r == Role::Host;
	NetLog("rol: %s", r == Role::Host ? "anfitrion" : (r == Role::Client ? "cliente" : "ninguno"));
	TearDown();
	for (uint8_t id = 0; id < NumIds; id++)
		ResetPeer(id);
	LostAt.fill(0);
	AwaitDrop.fill(false);
	LastSentMs.fill(0);
	MyTok = static_cast<uint16_t>(MyTok + 1 + (svcGetSystemTick() & 0xFF)); // sesion nueva, distinta de la anterior
	if (MyTok == 0)
		MyTok = 1;
	Delivered.clear();
	OobQueue.clear();
	DisconnectQueue.clear();
	CurRole = r;
	CState = ClientState::Init;
	HState = HostState::Init;
	HostRetryMs = 0;
	LastMask = 0;
	FlushLog();
}

} // namespace

protocol_uds::protocol_uds()
{
	EnsureUds();
}

protocol_uds::~protocol_uds()
{
	SetRole(Role::None);
}

void protocol_uds::prepare_host(bool host)
{
	SetRole(host ? Role::Host : Role::Client);
}

void protocol_uds::disconnect(const endpoint &peer)
{
	if (peer.id == 0 || peer.id >= NumIds)
		return;
	const bool linked = CurRole == Role::Host ? (LastMask & (1 << (peer.id - 1))) != 0
	                                          : (peer.id == 1 && CState == ClientState::Connected);
	ResetPeer(peer.id);
	Peers[peer.id].active = linked;
}

namespace {
// todo (tambien lo "fuera de banda") va por el canal fiable, troceado al enviar
void QueueReliable(uint8_t id, const buffer_t &data)
{
	// el cliente solo habla con el anfitrion (ruta = destino final);
	// el anfitrion habla con cada cliente (ruta = 1, el origen es el)
	if (CurRole == Role::Client)
		QueueRouted(1, id, data.data(), data.size());
	else
		QueueRouted(id, 1, data.data(), data.size());
}
/** en el cliente, los otros clientes (id 2..) se alcanzan a traves del anfitrion */
bool PeerUsable(uint8_t id)
{
	if (id == 0 || id >= NumIds)
		return false;
	if (CurRole == Role::Client && id >= 2)
		return Peers[1].active;
	return Peers[id].active;
}
} // namespace

namespace {
/** HS3DS-RED3: manda ya lo que haya en cola (sin recibir ni consultar la radio) */
void SendNow()
{
	if (InService || CurRole == Role::None || UdsState != 1)
		return;
	const u64 tmN0 = svcGetSystemTick(); /* HS3DS-RED10e */
	InService = true;
	if (CurRole == Role::Host && HState == HostState::Ready) {
		for (uint8_t id = 2; id < NumIds; id++)
			if (Peers[id].active && LostAt[id] == 0 && !Peers[id].pending.empty())
				SendToPeer(id);
	} else if (CurRole == Role::Client && CState == ClientState::Connected && Peers[1].active && !Peers[1].pending.empty()) {
		SendToPeer(1);
	}
	InService = false;
	TmNow += svcGetSystemTick() - tmN0; /* HS3DS-RED10f */
}
} // namespace

std::expected<void, PacketError> protocol_uds::send(const endpoint &peer, const buffer_t &data)
{
	if (!PeerUsable(peer.id))
		return std::unexpected(PacketError("3DS local: companero no conectado"));
	QueueReliable(peer.id, data);
	Service();
	SendNow(); /* HS3DS-RED3 */
	return {};
}

bool protocol_uds::send_oob(const endpoint &peer, const buffer_t &data) const
{
	if (!PeerUsable(peer.id))
		return false;
	if (++LogMsgOut <= 20 || LogMsgOut % 200 == 0)
		NetLog("(n%u) OOB a %u (%u bytes)", static_cast<unsigned>(LogMsgOut), peer.id, static_cast<unsigned>(data.size()));
	QueueReliable(peer.id, data);
	return true;
}

bool protocol_uds::send_oob_mc(const buffer_t &data) const
{
	if (CurRole == Role::Client) {
		if (CState != ClientState::Connected || !Peers[1].active)
			return false;
		// el juego pide la lista cada 10 ms mientras espera; con una cada 250 ms basta
		static uint32_t lastReq = 0;
		const uint32_t now = NowMs();
		if (lastReq != 0 && now - lastReq < 250)
			return true;
		lastReq = now;
		if (++LogReq <= 20 || LogReq % 200 == 0)
			NetLog("(n%u) cliente: peticion de partidas (%u bytes)", static_cast<unsigned>(LogReq), static_cast<unsigned>(data.size()));
		QueueReliable(1, data);
		return true;
	}
	if (CurRole == Role::Host) {
		for (uint8_t id = 2; id < NumIds; id++)
			if (Peers[id].active)
				QueueReliable(id, data);
		return true;
	}
	return false;
}

bool protocol_uds::recv(endpoint &peer, buffer_t &data)
{
	Service();
	if (!OobQueue.empty()) {
		peer.id = OobQueue.front().first;
		data = std::move(OobQueue.front().second);
		OobQueue.pop_front();
		return true;
	}
	if (!Delivered.empty()) {
		peer.id = Delivered.front().first;
		data = std::move(Delivered.front().second);
		Delivered.pop_front();
		return true;
	}
	return false;
}

bool protocol_uds::get_disconnected(endpoint &peer)
{
	if (DisconnectQueue.empty())
		return false;
	peer.id = DisconnectQueue.front();
	DisconnectQueue.pop_front();
	if (AwaitDrop[peer.id]) {
		// el juego ya se entera de la desconexion; el companero puede empezar de cero
		AwaitDrop[peer.id] = false;
		const bool linked = CurRole == Role::Host ? (LastMask & (1 << (peer.id - 1))) != 0
		                                          : (peer.id == 1 && CState == ClientState::Connected);
		if (linked)
			ActivatePeer(peer.id);
	}
	return true;
}

std::expected<bool, PacketError> protocol_uds::network_online()
{
	if (UdsState == 0)
		return std::unexpected(PacketError("No se pudo iniciar la red local de la 3DS (activa la conexion inalambrica)"));
	if (CurRole == Role::None)
		SetRole(Role::Client);
	Service();
	if (CurRole == Role::Host)
		return HState == HostState::Ready;
	return CState == ClientState::Connected;
}

std::expected<bool, PacketError> protocol_uds::peers_ready()
{
	return network_online();
}

bool protocol_uds::is_peer_connected(endpoint &peer)
{
	return PeerUsable(peer.id);
}

std::string protocol_uds::make_default_gamename()
{
	static const char hex[] = "0123456789abcdef";
	const unsigned v = static_cast<unsigned>(svcGetSystemTick() >> 8);
	std::string name = "3ds-";
	for (int i = 0; i < 4; i++)
		name += hex[(v >> (i * 4 + 3)) & 0xF];
	return name;
}

} // namespace devilution::net
