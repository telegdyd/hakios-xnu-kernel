// sapd serves the on-device AMS and AuthKit clients using ipatool's SAP, StoreAMD, and ADI engines.
package main

import (
	"bytes"
	"context"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/byteness/keyring"
	"github.com/majd/ipatool/v2/internal/sap"
	"github.com/majd/ipatool/v2/internal/sap/assets"
	"github.com/majd/ipatool/v2/internal/sap/machine"
	"github.com/majd/ipatool/v2/internal/storeauth"
)

const (
	machineDSID        = ^uint64(1)
	storeKBSyncDSID    = ^uint64(1)
	storeProvisionURL  = "https://auth.itunes.apple.com/auth/v1/otp/1.5/finish"
	storeUserAgent     = "Configurator/2.21 (Macintosh; OS X 27.0.1; 26A434) AppleWebKit/0625.2.5.11.6"
	storeStateKey      = "anisette-v4"
	anisetteClientInfo = "<MacBookPro13,3> <Mac OS X;10.12.6;16G29> <com.apple.AuthKit/1 (com.apple.akd/1.0)>"
)

var config = sap.Config{
	SetupURL:       "https://fpinit.itunes.apple.com/v1/signSapSetup/legacy",
	CertificateURL: "https://s.mzstatic.com/sap/setupCert.plist",
	Version:        200,
	HardwareID:     []byte{0x02, 0x48, 0x4b, 0x49, 0x4f, 0x53}, // 0x02 + "HKIOS"
}

var (
	// Two locks, so that a signature (10 ms) never waits for anisette or a proof (seconds): the App Store asks
	// for both as it starts, and draws nothing until its signatures come.
	signMu sync.Mutex // the signer
	adiMu  sync.Mutex // the ADI machines, their state in the keyring and the caches of what they made

	signer sap.ActionSigner

	ringMu sync.Mutex
	ring   keyring.Keyring

	adiCache    map[string]string
	adiCachedAt time.Time
	adiBundle   *assets.Bundle
	// The ADI stays open between codes, as adid does on an iPhone: opening one starts four emulated programs of
	// Apple's (about 9 s of CPU, every minute or so while akd and familycircled ask), asking an open one is quick.
	adiWarm   *machine.ModernADI
	adiWarmID []byte

	amdCache = map[string]amdCacheEntry{}

	authCacheMu   sync.Mutex
	authCacheBody []byte
	authCacheHdrs map[string][]string
	authCacheAt   time.Time
)

type amdCacheEntry struct {
	hdrs map[string]string
	at   time.Time
}

type storeSession struct {
	GUID string `json:"guid"`
}

type kbsyncEntry struct {
	DSID uint64 `json:"dsid"`
	GUID string `json:"guid"`
	Data string `json:"data"`
}

type anisetteState struct {
	Identifier   []byte
	Provisioning []byte
	RoutingInfo  uint64
}

// lockedKeyring is a keyring both locks' holders may use at once.
type lockedKeyring struct {
	keyring.Keyring
	mu sync.Mutex
}

func (k *lockedKeyring) Get(key string) (keyring.Item, error) {
	k.mu.Lock()
	defer k.mu.Unlock()
	return k.Keyring.Get(key)
}

func (k *lockedKeyring) Set(item keyring.Item) error {
	k.mu.Lock()
	defer k.mu.Unlock()
	return k.Keyring.Set(item)
}

func (k *lockedKeyring) Remove(key string) error {
	k.mu.Lock()
	defer k.mu.Unlock()
	return k.Keyring.Remove(key)
}

func openKeyring() (keyring.Keyring, error) {
	ringMu.Lock()
	defer ringMu.Unlock()
	if ring != nil {
		return ring, nil
	}
	// sapd's state belongs on the data volume, which is writable. The image's
	// HOME (/usr/local/sapd-home) is read-only, so a fallback there silently
	// loses the anisette state on every write and provisions a new MID each time.
	dir := "/private/var/local/sapd/ipatool-keyring"
	if err := os.MkdirAll(dir, 0700); err != nil {
		return nil, err
	}
	pass := os.Getenv("SAPD_KEYRING_PASSPHRASE")
	if pass == "" {
		pass = "hakios"
	}
	r, err := keyring.Open(keyring.Config{
		ServiceName:     "ipatool-auth.service",
		AllowedBackends: []keyring.BackendType{keyring.FileBackend},
		FileDir:         dir,
		FilePasswordFunc: func(string) (string, error) {
			return pass, nil
		},
	})
	if err != nil {
		return nil, err
	}
	ring = &lockedKeyring{Keyring: r}
	return ring, nil
}

func resolveHardwareID(r keyring.Keyring) []byte {
	if data, err := os.ReadFile("/private/var/local/sapd/store_session.json"); err == nil {
		var s storeSession
		if json.Unmarshal(data, &s) == nil && len(s.GUID) > 0 {
			if b, err2 := hex.DecodeString(s.GUID); err2 == nil && len(b) > 0 {
				return b
			}
		}
	}
	if r != nil {
		if item, err := r.Get("kbsync-v1"); err == nil {
			var e kbsyncEntry
			if json.Unmarshal(item.Data, &e) == nil && len(e.GUID) > 0 {
				if b, err2 := hex.DecodeString(e.GUID); err2 == nil && len(b) > 0 {
					return b
				}
			}
		}
	}
	return config.HardwareID
}

// get returns a live signer, (re)building it if needed. Caller must hold signMu.
func get() (sap.ActionSigner, error) {
	if signer != nil {
		return signer, nil
	}
	cfg := config
	if kr, err := openKeyring(); err == nil {
		cfg.HardwareID = resolveHardwareID(kr)
	}
	s, err := sap.NewSigner(context.Background(), cfg)
	if err != nil {
		return nil, err
	}
	signer = s
	return signer, nil
}

func drop() {
	if signer != nil {
		_ = signer.Close()
		signer = nil
	}
}

func sign(body []byte) ([]byte, error) {
	signMu.Lock()
	defer signMu.Unlock()
	s, err := get()
	if err != nil {
		return nil, err
	}
	sig, err := s.Sign(body)
	if err != nil {
		drop()
		s, err2 := get()
		if err2 != nil {
			return nil, err2
		}
		return s.Sign(body)
	}
	return sig, nil
}

func handleSign(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	body, err := io.ReadAll(r.Body)
	if err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	start := time.Now()
	sig, err := sign(body)
	if err != nil {
		log.Printf("sign(%d bytes) failed: %v", len(body), err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	log.Printf("sign(%d bytes) -> signature %d bytes (%s)", len(body), len(sig), time.Since(start).Round(time.Millisecond))
	w.Header().Set("Content-Type", "application/octet-stream")
	_, _ = w.Write(sig)
}

func handleAMD(w http.ResponseWriter, r *http.Request) {
	ep := r.URL.Query().Get("url")
	if ep == "" {
		http.Error(w, "missing url", http.StatusBadRequest)
		return
	}
	start := time.Now()
	adiMu.Lock()
	defer adiMu.Unlock()
	if ce, ok := amdCache[ep]; ok && time.Since(ce.at) < 30*time.Second {
		w.Header().Set("Content-Type", "application/json")
		_ = json.NewEncoder(w).Encode(ce.hdrs)
		return
	}
	kr, err := openKeyring()
	if err != nil {
		log.Printf("amd: keyring open failed: %v", err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	item, err := kr.Get(storeStateKey)
	if err != nil {
		log.Printf("amd: keyring get anisette-v4 failed: %v", err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	hwID := resolveHardwareID(kr)
	hdrs, updated, err := storeauth.StoreAMDHeaders(context.Background(), item.Data, ep, hwID)
	if err != nil {
		log.Printf("amd(%s) failed: %v", ep, err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	if len(updated) > 0 {
		_ = kr.Set(keyring.Item{Key: storeStateKey, Data: updated})
	}
	amdCache[ep] = amdCacheEntry{hdrs: hdrs, at: time.Now()}
	log.Printf("amd(%s) -> %d headers (%s)", ep, len(hdrs), time.Since(start).Round(time.Millisecond))
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(hdrs)
}

// provisionStore answers the store's X-Apple-AMD-Action "SP": the state it leaves in the keyring is what
// handleAMD makes the X-Apple-AMD proof from. Caller must hold adiMu.
func provisionStore(ctx context.Context, challenge string) error {
	kr, err := openKeyring()
	if err != nil {
		return err
	}
	// the machine's identity; the store's provisioning is kept apart from the one akd's anisette uses
	ids, err := generateAnisette(ctx)
	if err != nil {
		return fmt.Errorf("machine identity: %w", err)
	}
	identity := make(http.Header)
	for k, v := range ids {
		identity.Set(k, v)
	}
	st, err := loadAnisetteState(ctx)
	if err != nil {
		return err
	}
	encoded, err := json.Marshal(st)
	if err != nil {
		return err
	}
	if adiBundle == nil {
		b, err := assets.Load(ctx)
		if err != nil {
			return err
		}
		adiBundle = &b
	}
	hwID := resolveHardwareID(kr)
	kbsync, err := machine.GenerateKBSync(ctx, *adiBundle, hwID, storeKBSyncDSID)
	if err != nil {
		return fmt.Errorf("kbsync: %w", err)
	}
	updated, err := storeauth.ProvisionStoreAnisette(ctx, storeauth.NewHTTPClient(nil), encoded, challenge,
		storeProvisionURL, storeUserAgent, base64.StdEncoding.EncodeToString(kbsync), hwID, identity)
	if err != nil {
		return err
	}
	amdCache = map[string]amdCacheEntry{}
	return kr.Set(keyring.Item{Key: storeStateKey, Data: updated})
}

func handleAMDProvision(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	challenge, err := io.ReadAll(io.LimitReader(r.Body, 1<<20))
	if err != nil || len(challenge) == 0 {
		http.Error(w, "missing provisioning data", http.StatusBadRequest)
		return
	}
	adiMu.Lock()
	defer adiMu.Unlock()
	start := time.Now()
	if err := provisionStore(context.Background(), strings.TrimSpace(string(challenge))); err != nil {
		log.Printf("amd-provision failed after %s: %v", time.Since(start).Round(time.Millisecond), err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	log.Printf("amd-provision: the store's anisette is provisioned (%s)", time.Since(start).Round(time.Millisecond))
	w.WriteHeader(http.StatusNoContent)
}

// handleAMDErase answers the store's "RP": the next request goes out without a proof and is told to provision.
func handleAMDErase(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "POST only", http.StatusMethodNotAllowed)
		return
	}
	adiMu.Lock()
	defer adiMu.Unlock()
	kr, err := openKeyring()
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	_ = kr.Remove(storeStateKey)
	amdCache = map[string]amdCacheEntry{}
	log.Printf("amd-erase: the store's anisette is gone")
	w.WriteHeader(http.StatusNoContent)
}

// handleGUID says which device the proofs are made for; the store's requests must carry the same guid.
func handleGUID(w http.ResponseWriter, r *http.Request) {
	kr, _ := openKeyring()
	w.Header().Set("Content-Type", "text/plain")
	_, _ = io.WriteString(w, strings.ToUpper(hex.EncodeToString(resolveHardwareID(kr))))
}

func handleKBSync(w http.ResponseWriter, r *http.Request) {
	kr, err := openKeyring()
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	item, err := kr.Get("kbsync-v1")
	if err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	var e kbsyncEntry
	if err := json.Unmarshal(item.Data, &e); err != nil {
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "text/plain")
	_, _ = w.Write([]byte(e.Data))
}

func loadAnisetteState(ctx context.Context) (*anisetteState, error) {
	kr, err := openKeyring()
	if err != nil {
		return nil, err
	}
	var raw []byte
	if item, err := kr.Get("gsa-anisette-v1"); err == nil {
		raw = item.Data
	}
	var st anisetteState
	if len(raw) == 0 || json.Unmarshal(raw, &st) != nil || len(st.Provisioning) == 0 || len(st.Identifier) != 16 {
		log.Printf("anisette: provisioning fresh private ADI state...")
		client := storeauth.NewHTTPClient(nil)
		_, updated, err := storeauth.AnisetteHeaders(ctx, client, raw)
		if err != nil {
			return nil, err
		}
		if err := kr.Set(keyring.Item{Key: "gsa-anisette-v1", Data: updated}); err != nil {
			log.Printf("anisette: warning saving gsa-anisette-v1: %v", err)
		}
		if err := json.Unmarshal(updated, &st); err != nil {
			return nil, err
		}
		log.Printf("anisette: provisioned private ADI (rinfo=%d)", st.RoutingInfo)
	}
	return &st, nil
}

func generateAnisette(ctx context.Context) (map[string]string, error) {
	if adiCache != nil && time.Since(adiCachedAt) < 45*time.Second {
		return adiCache, nil
	}
	st, err := loadAnisetteState(ctx)
	if err != nil {
		return nil, err
	}
	if adiBundle == nil {
		b, err := assets.Load(ctx)
		if err != nil {
			return nil, err
		}
		adiBundle = &b
	}
	start := time.Now()
	mid, otp, err := requestOTP(ctx, st)
	if err != nil {
		return nil, err
	}
	if updatedProv, serr := adiWarm.State(); serr == nil && len(updatedProv) > 0 {
		st.Provisioning = updatedProv
		if enc, merr := json.Marshal(st); merr == nil {
			if kr, kerr := openKeyring(); kerr == nil {
				_ = kr.Set(keyring.Item{Key: "gsa-anisette-v1", Data: enc})
			}
		}
	}
	adiCache = buildAnisetteJSON(st, mid, otp)
	adiCachedAt = time.Now()
	log.Printf("anisette: generated OTP (rinfo=%d) (%s)", st.RoutingInfo, time.Since(start).Round(time.Millisecond))
	return adiCache, nil
}

// requestOTP asks the open ADI for a code, opening it first when there is none or it belongs to another identity.
// A failure closes it: the one retry opens a fresh ADI from the state in the keyring. Caller must hold adiMu.
func requestOTP(ctx context.Context, st *anisetteState) ([]byte, []byte, error) {
	for attempt := 0; ; attempt++ {
		if adiWarm != nil && !bytes.Equal(adiWarmID, st.Identifier) {
			closeWarmADI()
		}
		if adiWarm == nil {
			adi, err := machine.OpenModernADI(ctx, *adiBundle, st.Identifier, st.Provisioning)
			if err != nil {
				return nil, nil, err
			}
			adiWarm, adiWarmID = adi, append([]byte(nil), st.Identifier...)
		}
		mid, otp, err := adiWarm.RequestOTP(machineDSID)
		if err == nil {
			return mid, otp, nil
		}
		closeWarmADI()
		if attempt > 0 {
			return nil, nil, err
		}
		log.Printf("anisette: the open ADI failed (%v); opening a fresh one", err)
	}
}

func closeWarmADI() {
	if adiWarm != nil {
		_ = adiWarm.Close()
	}
	adiWarm, adiWarmID = nil, nil
}

func buildAnisetteJSON(st *anisetteState, mid, otp []byte) map[string]string {
	digest := sha256.Sum256(st.Identifier)
	enc := hex.EncodeToString(st.Identifier)
	deviceID := enc[0:8] + "-" + enc[8:12] + "-" + enc[12:16] + "-" + enc[16:20] + "-" + enc[20:32]
	now := time.Now().UTC()
	return map[string]string{
		"X-Apple-I-Client-Time": now.Format("2006-01-02T15:04:05Z"),
		"X-Apple-I-MD":          base64.StdEncoding.EncodeToString(otp),
		"X-Apple-I-MD-M":        base64.StdEncoding.EncodeToString(mid),
		"X-Apple-I-MD-RINFO":    strconv.FormatUint(st.RoutingInfo, 10),
		"X-Apple-I-MD-LU":       hex.EncodeToString(digest[:]),
		"X-Apple-I-SRL-NO":      "0",
		"X-Apple-I-TimeZone":    "UTC",
		"X-Apple-Locale":        "en_US",
		"X-Mme-Device-Id":       deviceID,
		"X-MMe-Client-Info":     anisetteClientInfo,
	}
}

func handleAnisette(w http.ResponseWriter, r *http.Request) {
	adiMu.Lock()
	defer adiMu.Unlock()
	out, err := generateAnisette(context.Background())
	if err != nil {
		log.Printf("anisette failed: %v", err)
		http.Error(w, err.Error(), http.StatusInternalServerError)
		return
	}
	w.Header().Set("Content-Type", "application/json")
	_ = json.NewEncoder(w).Encode(out)
}

func handleAuthCachePut(w http.ResponseWriter, r *http.Request) {
	body, err := io.ReadAll(r.Body)
	if err != nil || len(body) == 0 {
		http.Error(w, "empty body", http.StatusBadRequest)
		return
	}
	var payload struct {
		Body    string              `json:"body"`
		Headers map[string][]string `json:"headers"`
	}
	if err := json.Unmarshal(body, &payload); err != nil {
		http.Error(w, err.Error(), http.StatusBadRequest)
		return
	}
	raw, err := base64.StdEncoding.DecodeString(payload.Body)
	if err != nil || len(raw) == 0 {
		http.Error(w, "bad base64 body", http.StatusBadRequest)
		return
	}
	authCacheMu.Lock()
	authCacheBody = raw
	authCacheHdrs = payload.Headers
	authCacheAt = time.Now()
	authCacheMu.Unlock()
	log.Printf("auth-cache: stored %d bytes (%d header keys)", len(raw), len(payload.Headers))
	w.WriteHeader(http.StatusOK)
}

func handleAuthCacheGet(w http.ResponseWriter, r *http.Request) {
	authCacheMu.Lock()
	body := authCacheBody
	hdrs := authCacheHdrs
	at := authCacheAt
	authCacheMu.Unlock()
	if len(body) == 0 || time.Since(at) > 5*time.Minute {
		http.Error(w, "cache miss", http.StatusNotFound)
		return
	}
	for k, vals := range hdrs {
		for _, v := range vals {
			w.Header().Add(k, v)
		}
	}
	if w.Header().Get("Content-Type") == "" {
		w.Header().Set("Content-Type", "application/x-apple-plist")
	}
	w.WriteHeader(http.StatusOK)
	_, _ = w.Write(body)
}

func main() {
	log.SetOutput(os.Stderr)
	homeCandidates := []string{"/private/var/local/sapd/sapd-home"}
	if exe, err := os.Executable(); err == nil {
		homeCandidates = append(homeCandidates, filepath.Join(filepath.Dir(exe), "sapd-home"))
	}
	for _, home := range homeCandidates {
		if _, err := os.Stat(filepath.Join(home, "Library", "Caches", "ipatool", "sap")); err == nil {
			os.Setenv("HOME", home)
			break
		}
	}
	go func() {
		signMu.Lock()
		if _, err := get(); err != nil {
			log.Printf("warning: initial signer setup failed (will retry on first request): %v", err)
		} else {
			log.Printf("sapd: signer ready")
		}
		signMu.Unlock()

		adiMu.Lock()
		if _, err := generateAnisette(context.Background()); err != nil {
			log.Printf("warning: initial ADI warm-up failed (will retry on first /anisette): %v", err)
		}
		adiMu.Unlock()
	}()
	http.HandleFunc("/sign", handleSign)
	http.HandleFunc("/amd", handleAMD)
	http.HandleFunc("/amd-provision", handleAMDProvision)
	http.HandleFunc("/amd-erase", handleAMDErase)
	http.HandleFunc("/guid", handleGUID)
	http.HandleFunc("/kbsync", handleKBSync)
	http.HandleFunc("/anisette", handleAnisette)
	http.HandleFunc("/auth-cache-put", handleAuthCachePut)
	http.HandleFunc("/auth-cache", handleAuthCacheGet)
	const addr = "127.0.0.1:8099"
	log.Printf("sapd: listening on %s", addr)
	log.Fatal(http.ListenAndServe(addr, nil))
}
