// SPDX-License-Identifier: GPL-2.0-only
// avgphone – ReelBox AVG II Web-App & Fernbedienung direkt auf VDR 2.8.4 (SVDRP + streamdev).
package main

import (
	"context"
	"encoding/json"
	"flag"
	"fmt"
	"net"
	"net/http"
	"os"
	"os/signal"
	"strings"
	"syscall"
	"time"
	_ "time/tzdata"

	"vdrsystem.local/avgphone/auth"
	"vdrsystem.local/avgphone/daten"
	"vdrsystem.local/avgphone/media"
	"vdrsystem.local/avgphone/nas"
	"vdrsystem.local/avgphone/produkt"
	"vdrsystem.local/avgphone/server"
	"vdrsystem.local/avgphone/svdrp"
	"vdrsystem.local/avgphone/updater"
)

func main() {
	var (
		nasDaemon    = flag.Bool("nas", false, "Privilegierten NAS-Mount-Dienst auf Unix-Socket starten")
		followLAN    = flag.Bool("follow-lan", false, "Dynamisch an IP aus /run/avg.address + 127.0.0.1 binden")
		addrFile     = flag.String("addr-file", "/run/avg.address", "Pfad zur LAN-IP-Datei für --follow-lan")
		port         = flag.Int("port", 8089, "HTTP-Port für --follow-lan")
		listenAddr   = flag.String("listen", "127.0.0.1:8089", "HTTP-Bind-Adresse (wenn nicht --follow-lan)")
		svdrpAddr    = flag.String("svdrp", "127.0.0.1:26419", "SVDRP-Adresse von VDR")
		streamdev    = flag.String("streamdev", "127.0.0.1:3000", "HTTP-Adresse von streamdev-server")
		stateDir     = flag.String("state-dir", "/run/avgphone", "Verzeichnis für Kopplungsdateien (pair.pin, pair.qr)")
		sessionsDir  = flag.String("sessions-dir", "", "Dauerhaftes Verzeichnis für gespeicherte Kopplungen (sessions.json, 0600)")
		workDir      = flag.String("work-dir", "/tmp", "Temporäres Verzeichnis für HLS-Segmente")
		videoDir     = flag.String("video-dir", "/run/vdr/video", "VDR-Videoverzeichnis zum direkten Lesen von info/resume/marks")
		fontDir      = flag.String("font-dir", "/usr/share/fonts", "Verzeichnis mit Lato-Regular.ttf und Lato-Heavy.ttf")
		ffmpegPath   = flag.String("ffmpeg", "", "Pfad zu reel-media oder ffmpeg (leer = automatisch)")
		nasSocket    = flag.String("nas-socket", nas.DefaultSocket, "Unix-Socket des NAS-Dienstes")
		nasPlanDir   = flag.String("nas-plan-dir", "/aufnahme/plan", "Verzeichnis für netz.json (--nas)")
		nasSecret    = flag.String("nas-secret", "/aufnahme/.avg-smb", "Root-Datei für SMB-Anmeldung (--nas)")
		nasMountDir  = flag.String("nas-mount-dir", "/run/vdr/video/NAS", "Zielverzeichnis für NAS-Archiv (--nas)")
		allowAnyHost = flag.Bool("allow-any-host", false, "Beliebigen Host-Header akzeptieren (Labor/Entwicklung)")
		datenSync      = flag.Bool("daten-sync", false, "Anbieter- und Versionsdaten einmalig ueber HTTPS pruefen/laden")
		datenPersist   = flag.String("daten-persist", "/aufnahme/vdr/daten", "Dauerhaftes Verzeichnis fuer gepruefte Anbieterdaten (nur HDD)")
		updateCheck    = flag.Bool("update-check", false, "Software-Aktualisierung pruefen und Status als JSON/Text ausgeben")
		updateRefresh  = flag.Bool("refresh", false, "Vor --update-check zuerst frisch ueber HTTPS abrufen (aktualisiert last-check.json)")
		sntpSync       = flag.Bool("sntp-sync", false, "Uhrzeit einmalig ueber DNS/SNTP abfragen (mit --sntp-apply uebernehmen)")
		sntpApply      = flag.Bool("sntp-apply", false, "Abgefragte SNTP-Zeit auf die Systemuhr uebernehmen")
		updateApply    = flag.Bool("update-apply", false, "Signierte Software-Aktualisierung laden, pruefen und in freien Slot installieren")
		confirmedAtTV  = flag.Bool("confirmed-at-tv", false, "Ausdrueckliche Bestaetigung am Fernseher (Pflicht fuer --update-apply)")
		targetVersion  = flag.String("target-version", "", "Optionale Zielversion fuer --update-apply")
		allowDowngrade = flag.Bool("allow-downgrade", false, "Ausdrueckliche Wahl eines Rueckschritts auf aeltere signierte Fassung")
		showVersion    = flag.Bool("version", false, "Version ausgeben und beenden")
	)
	flag.Parse()

	if *showVersion {
		fmt.Printf("%s (%s)\n", produkt.NameVersion(), server.Version)
		return
	}

	if *sntpSync {
		sntpCtx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		res, err := daten.SyncClockViaSNTP(sntpCtx, nil, *sntpApply)
		if err != nil {
			fmt.Fprintf(os.Stderr, "SNTP fehlgeschlagen: %v\n", err)
			os.Exit(1)
		}
		fmt.Printf("SNTP OK: server=%s addr=%s utc=%s offset=%s applied=%v\n",
			res.Server, res.Addr, res.Time.Format(time.RFC3339), res.Offset.Round(time.Millisecond), *sntpApply)
		return
	}

	datenMgr := daten.NewManager(daten.Config{
		PersistDir: *datenPersist,
	})
	if *updateCheck || *updateApply {
		sv := svdrp.New(svdrp.Config{Addr: *svdrpAddr, DialTimeout: 2 * time.Second, CommandTimeout: 4 * time.Second})
		defer sv.Close()
		upMgr := updater.NewManager(updater.Config{Daten: datenMgr, SVDRP: sv})
		if *updateCheck {
			if *updateRefresh {
				syncCtx, syncCancel := context.WithTimeout(context.Background(), 20*time.Second)
				_, _ = datenMgr.Sync(syncCtx, true)
				syncCancel()
			}
			chkCtx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
			defer cancel()
			info := upMgr.Check(chkCtx)
			out, _ := json.MarshalIndent(info, "", "  ")
			fmt.Println(string(out))
			return
		}
		apCtx, cancel := context.WithTimeout(context.Background(), 4*time.Minute)
		defer cancel()
		if err := upMgr.ApplyConfirmed(apCtx, *targetVersion, *allowDowngrade, *confirmedAtTV); err != nil {
			fmt.Fprintf(os.Stderr, "Update fehlgeschlagen: %v\n", err)
			os.Exit(1)
		}
		fmt.Println("Update geprueft und in freien Platz installiert.")
		return
	}
	if *datenSync {
		syncCtx, cancel := context.WithTimeout(context.Background(), 25*time.Second)
		defer cancel()
		st, err := datenMgr.Sync(syncCtx, true)
		if err != nil {
			fmt.Printf("Anbieterdaten: %s (Stand %s erhalten)\n", err.Error(), st.Stand)
			os.Exit(1)
		}
		if st.LastResult == "keine_neuigkeiten" {
			fmt.Printf("Anbieterdaten: keine Neuigkeiten (Stand %s, %d Anbieter aktiv)\n",
				st.Stand, st.ProviderCount)
			return
		}
		fmt.Printf("Anbieterdaten geprueft: Stand %s, Generation %d, %d Anbieter (%s)\n",
			st.Stand, st.Generation, st.ProviderCount, st.LastResult)
		return
	}

	if *nasDaemon {
		runNASDaemon(*nasSocket, *nasPlanDir, *nasSecret, *nasMountDir, *svdrpAddr)
		return
	}

	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGTERM, syscall.SIGINT)
	defer stop()

	svdrpClient := svdrp.New(svdrp.Config{
		Addr:           *svdrpAddr,
		DialTimeout:    2 * time.Second,
		CommandTimeout: 5 * time.Second,
		IdleTimeout:    25 * time.Second,
		CacheTTL:       2 * time.Second,
	})
	defer svdrpClient.Close()

	authMgr, err := auth.NewManagerWithSessions(*stateDir, *sessionsDir)
	if err != nil {
		fmt.Fprintf(os.Stderr, "avgphone: Kopplung konnte nicht initialisiert werden: %v\n", err)
		os.Exit(1)
	}

	mediaMgr := media.NewManager(media.Config{
		StreamdevAddr: *streamdev,
		WorkDir:       *workDir,
		FFmpegPath:    *ffmpegPath,
		MaxViewers:    media.MaxViewers,
	})
	defer mediaMgr.Close()

	nasClient := nas.NewClient(*nasSocket, *allowAnyHost, func() {
		updrCtx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		_, _ = svdrpClient.Do(updrCtx, "UPDR")
		svdrpClient.InvalidatePrefix("PLUG avgweb LREC", "PLUG avgweb RSEQ", "LSTR", "STAT")
	})

	datenMgr.StartDailyLoop(ctx)
	updaterMgr := updater.NewManager(updater.Config{
		Daten: datenMgr,
		SVDRP: svdrpClient,
	})

	srv := server.New(server.Config{
		AllowAnyHost: *allowAnyHost || *followLAN,
		FontDir:      *fontDir,
		VideoDir:     *videoDir,
		Version:      server.Version,
		SVDRP:        svdrpClient,
		Auth:         authMgr,
		Media:        mediaMgr,
		NAS:          nasClient,
		Daten:        datenMgr,
		Updater:      updaterMgr,
	})

	if *followLAN {
		if err := serveFollowLAN(ctx, *addrFile, *port, srv); err != nil {
			fmt.Fprintf(os.Stderr, "avgphone: %v\n", err)
			os.Exit(1)
		}
		return
	}

	httpSrv := &http.Server{
		Addr:              *listenAddr,
		Handler:           srv,
		ReadHeaderTimeout: 5 * time.Second,
		IdleTimeout:       60 * time.Second,
	}
	go func() {
		<-ctx.Done()
		shCtx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		_ = httpSrv.Shutdown(shCtx)
	}()

	fmt.Printf("avgphone %s bereit auf http://%s (SVDRP=%s streamdev=%s)\n", server.Version, *listenAddr, *svdrpAddr, *streamdev)
	if err := httpSrv.ListenAndServe(); err != nil && err != http.ErrServerClosed {
		fmt.Fprintf(os.Stderr, "avgphone: HTTP-Fehler: %v\n", err)
		os.Exit(1)
	}
}

func runNASDaemon(socket, planDir, secretPath, mountDir, svdrpAddr string) {
	ctx, stop := signal.NotifyContext(context.Background(), syscall.SIGTERM, syscall.SIGINT)
	defer stop()

	notifyUPDR := func() {
		if svdrpAddr == "" {
			return
		}
		cl := svdrp.New(svdrp.Config{Addr: svdrpAddr, DialTimeout: 1500 * time.Millisecond, CommandTimeout: 3 * time.Second})
		defer cl.Close()
		updrCtx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		defer cancel()
		_, _ = cl.Do(updrCtx, "UPDR")
	}

	h, err := nas.NewHelper(nas.HelperConfig{
		SocketPath:  socket,
		PlanDir:     planDir,
		SecretPath:  secretPath,
		MountDir:    mountDir,
		SVDRPAddr:   svdrpAddr,
		OnFallback:  func(string) { notifyUPDR() },
		OnRemounted: notifyUPDR,
		Log:         os.Stdout,
	})
	if err != nil {
		fmt.Fprintf(os.Stderr, "avgphone --nas: %v\n", err)
		os.Exit(1)
	}
	if err := h.Start(); err != nil {
		fmt.Fprintf(os.Stderr, "avgphone --nas: Socket %s: %v\n", socket, err)
		os.Exit(1)
	}
	defer h.Close()
	fmt.Printf("avgphone --nas bereit auf %s\n", socket)
	<-ctx.Done()
}

// serveFollowLAN always binds 127.0.0.1:<port> and dynamically binds/rebinds
// the current LAN IPv4 written by dhcp.sh to /run/avg.address.
func serveFollowLAN(ctx context.Context, addrFile string, port int, handler http.Handler) error {
	loopSrv := &http.Server{
		Addr:              fmt.Sprintf("127.0.0.1:%d", port),
		Handler:           handler,
		ReadHeaderTimeout: 5 * time.Second,
		IdleTimeout:       60 * time.Second,
	}
	loopLn, err := net.Listen("tcp4", loopSrv.Addr)
	if err != nil {
		return err
	}
	go func() { _ = loopSrv.Serve(loopLn) }()
	defer func() {
		shCtx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
		defer cancel()
		_ = loopSrv.Shutdown(shCtx)
	}()

	var currentIP string
	var lanSrv *http.Server

	stopLAN := func() {
		if lanSrv != nil {
			shCtx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
			_ = lanSrv.Shutdown(shCtx)
			cancel()
			lanSrv = nil
		}
		currentIP = ""
	}
	defer stopLAN()

	reconcile := func() {
		raw, err := os.ReadFile(addrFile)
		if err != nil {
			stopLAN()
			return
		}
		cidr := strings.TrimSpace(string(raw))
		ip, _, _ := strings.Cut(cidr, "/")
		parsed := net.ParseIP(ip)
		if parsed == nil || parsed.To4() == nil || !parsed.IsPrivate() {
			stopLAN()
			return
		}
		if ip == currentIP && lanSrv != nil {
			return
		}
		stopLAN()
		bindAddr := fmt.Sprintf("%s:%d", ip, port)
		ln, err := net.Listen("tcp4", bindAddr)
		if err != nil {
			return
		}
		s := &http.Server{
			Addr:              bindAddr,
			Handler:           handler,
			ReadHeaderTimeout: 5 * time.Second,
			IdleTimeout:       60 * time.Second,
		}
		lanSrv = s
		currentIP = ip
		fmt.Printf("avgphone bereit auf http://%s\n", bindAddr)
		go func() { _ = s.Serve(ln) }()
	}

	reconcile()
	tick := time.NewTicker(2 * time.Second)
	defer tick.Stop()
	for {
		select {
		case <-ctx.Done():
			return nil
		case <-tick.C:
			reconcile()
		}
	}
}
