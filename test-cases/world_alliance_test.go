package testcases

import (
	"strconv"
	"strings"
	"testing"
	"time"

	"google.golang.org/protobuf/proto"

	pb "github.com/NumberMan1/slg-server/proto"
)

func TestAllianceRoomEconomyAndJointCombat(t *testing.T) {
	address, _ := startCPPGameServer(t, "127.0.0.1:0", "SLG_TEAM_ROOMS=2", "SLG_WORLD_IDLE_SECONDS=60", "SLG_WORLD_HOLD_SECONDS=7")
	world := directWorld(t, address)
	lobby := world("lobby", &pb.WorldRequest{ListRooms: true})
	if rooms := lobby.GetRooms(); len(rooms) != 4 || rooms[1].GetId() != "team-1" || rooms[1].GetCapacity() != 4 || lobby.GetSnapshot() != nil {
		t.Fatalf("invalid lobby: %v", lobby)
	}
	const room = "team-1"
	read := func(account string) *pb.WorldReply { return world(account, &pb.WorldRequest{Room: room}) }
	for i, player := range []struct {
		account  string
		alliance uint32
	}{{"west", 1}, {"east", 2}, {"north", 1}, {"south", 2}} {
		view := world(player.account, &pb.WorldRequest{Room: room, Alliance: player.alliance}).GetSnapshot()
		if view.GetYourPlayer() != uint32(i+1) || view.GetYourAlliance() != player.alliance || len(view.GetPlayers()) != i+1 {
			t.Fatalf("invalid alliance seat for %s: %v", player.account, view)
		}
		if i == 2 && world("guest", &pb.WorldRequest{Room: room, Alliance: 1}).GetResult() != pb.WorldResult_WORLD_RESULT_ALLIANCE_FULL {
			t.Fatal("an alliance accepted a third member")
		}
	}
	if reply := world("west", &pb.WorldRequest{Room: "team-2"}); reply.GetResult() != pb.WorldResult_WORLD_RESULT_ROOM_OCCUPIED_ELSEWHERE || reply.GetActiveRoom() != room {
		t.Fatalf("an occupied account could join another room: %v", reply)
	}
	if view := world("guest", &pb.WorldRequest{Room: "team-2"}).GetSnapshot(); len(view.GetPlayers()) != 1 ||
		view.GetRoom() != "team-2" || view.GetInstance() == read("west").GetSnapshot().GetInstance() {
		t.Fatalf("rooms did not isolate player lists and maps: %v", view)
	}
	wait := func(expect func(*pb.WorldReply) bool) *pb.WorldReply {
		t.Helper()
		deadline := time.Now().Add(9 * time.Second)
		for {
			reply := read("west")
			if expect(reply) {
				return reply
			}
			if time.Now().After(deadline) {
				t.Fatalf("room did not reach expected state: %v", reply)
			}
			time.Sleep(60 * time.Millisecond)
		}
	}
	order := func(account, id string, q, r int32, troops uint32, action pb.EconomyAction, reinforce uint64) *pb.WorldRequest {
		t.Helper()
		s := read(account).GetSnapshot()
		tile := tileAt(s, q, r)
		if tile == nil {
			t.Fatalf("missing target %d,%d", q, r)
		}
		return &pb.WorldRequest{Room: room, KnownInstance: s.GetInstance(), Order: &pb.MarchOrder{
			CommandId: id, TargetTileId: tile.GetId(), Troops: troops, EconomyAction: action,
			ContinuousBattle: action == pb.EconomyAction_ECONOMY_ACTION_UNSPECIFIED && reinforce == 0, ReinforceBattleId: reinforce,
		}}
	}
	send := func(player string, request *pb.WorldRequest) *pb.WorldReply {
		t.Helper()
		reply := world(player, request)
		if reply.GetResult() != pb.WorldResult_WORLD_RESULT_OK {
			t.Fatalf("%s could not execute %s: %v", player, request.GetOrder().GetCommandId(), reply)
		}
		return reply
	}
	for _, target := range []struct {
		player string
		q, r   int32
	}{{"west", -1, 0}, {"east", 1, 0}, {"north", 0, -1}, {"south", 0, 1}} {
		send(target.player, order(target.player, "expand", target.q, target.r, 20, 0, 0))
	}
	owned := wait(func(reply *pb.WorldReply) bool {
		s := reply.GetSnapshot()
		return tileAt(s, -1, 0).GetOwner() == 1 && tileAt(s, 1, 0).GetOwner() == 2 &&
			tileAt(s, 0, -1).GetOwner() == 3 && tileAt(s, 0, 1).GetOwner() == 4
	})
	if owned.GetEconomy().GetIncome() != 3 || owned.GetSnapshot().GetAvailableTroops() != 80 {
		t.Fatalf("land should generate grain without automatic recruits: %v", owned)
	}
	recruit := order("west", "recruit", -2, 0, 0, pb.EconomyAction_ECONOMY_ACTION_RECRUIT, 0)
	first := send("west", recruit)
	replayed := send("west", recruit)
	if first.GetSnapshot().GetAvailableTroops() != 100 || replayed.GetSnapshot().GetAvailableTroops() != 100 ||
		replayed.GetEconomy().GetGrain() < first.GetEconomy().GetGrain() {
		t.Fatalf("recruitment did not consume grain exactly once: %v / %v", first, replayed)
	}
	full := world("west", order("west", "recruit-at-capacity", -2, 0, 0, pb.EconomyAction_ECONOMY_ACTION_RECRUIT, 0))
	if full.GetResult() != pb.WorldResult_WORLD_RESULT_BARRACKS_FULL || full.GetSnapshot().GetAvailableTroops() != 100 ||
		full.GetEconomy().GetGrain() < replayed.GetEconomy().GetGrain() {
		t.Fatalf("recruiting at capacity should leave troops and grain intact: %v", full)
	}
	send("east", order("east", "ford", 0, 0, 60, 0, 0))
	wait(func(reply *pb.WorldReply) bool {
		return tileAt(reply.GetSnapshot(), 0, 0).GetOwner() == 2 && reply.GetEconomy().GetGrain() >= 45
	})
	farm := send("west", order("west", "build", -1, 0, 0, pb.EconomyAction_ECONOMY_ACTION_BUILD_FARM, 0))
	if !tileAt(farm.GetSnapshot(), -1, 0).GetFarm() || farm.GetEconomy().GetIncome() != 5 {
		t.Fatalf("farm did not increase income: %v", farm)
	}
	if got := world("west", order("west", "friendly-fire", 0, -1, 40, 0, 0)).GetResult(); got != pb.WorldResult_WORLD_RESULT_INVALID_TARGET {
		t.Fatalf("an alliance could attack its own member: %v", got)
	}
	send("west", order("west", "attack", 0, 0, 60, 0, 0))
	started := wait(func(reply *pb.WorldReply) bool { return len(reply.GetSnapshot().GetBattles()) == 1 })
	battle := started.GetSnapshot().GetBattles()[0]
	send("north", order("north", "attack-support", 0, 0, 20, 0, battle.GetBattleId()))
	if reply := world("north", &pb.WorldRequest{Room: room, LeaveSeat: read("north").GetSnapshot().GetYourSeat()}); reply.GetResult() != pb.WorldResult_WORLD_RESULT_LEAVE_BLOCKED || reply.GetLeftRoom() {
		t.Fatalf("an ally could leave with reinforcements in flight: %v", reply)
	}
	send("south", order("south", "defense-support", 0, 0, 20, 0, battle.GetBattleId()))
	withSupport := wait(func(reply *pb.WorldReply) bool {
		battles := reply.GetSnapshot().GetBattles()
		return len(battles) == 1 && len(battles[0].GetAllies()) == 2
	})
	view := withSupport.GetSnapshot()
	send("east", &pb.WorldRequest{Room: room, KnownInstance: view.GetInstance(), Order: &pb.MarchOrder{
		CommandId: "retreat", TargetTileId: battle.GetTargetTileId(), RetreatBattleId: battle.GetBattleId(),
	}})
	report := read("north").GetSnapshot().GetLastBattle()
	other := read("south").GetSnapshot().GetLastBattle()
	if report.GetAttackerReinforcements() != 20 || report.GetDefenderReinforcements() != 20 ||
		len(report.GetAllies()) != 2 || !report.GetCaptured() || !proto.Equal(report, other) {
		t.Fatalf("alliance members did not see the same supported settlement: %v / %v", report, other)
	}
	finished := wait(func(reply *pb.WorldReply) bool { return reply.GetSnapshot().GetMatch().GetWinner() != 0 }).GetSnapshot()
	if finished.GetMatch().GetWinningAlliance() != 1 ||
		!proto.Equal(finished.GetMatch(), read("north").GetSnapshot().GetMatch()) {
		t.Fatalf("allies did not share the win: %v", finished.GetMatch())
	}
	vote := &pb.WorldRequest{Room: room, KnownInstance: finished.GetInstance(), Rematch: true}
	for _, player := range []string{"west", "east", "north"} {
		if got := send(player, vote).GetSnapshot(); got.GetInstance() != finished.GetInstance() {
			t.Fatal("started a rematch before all occupied seats were ready")
		}
	}
	reset := send("south", vote)
	if got := reset.GetSnapshot(); got.GetInstance() == finished.GetInstance() || got.GetMatch().GetWinningAlliance() != 0 ||
		got.GetYourAlliance() != 2 || len(got.GetPlayers()) != 4 || tileAt(got, -1, 0).GetFarm() ||
		got.GetAvailableTroops() != 100 || reset.GetEconomy().GetIncome() != 2 || reset.GetEconomy().GetGrain() < 60 {
		t.Fatalf("team rematch did not reset land and economy: %v", reset)
	}
}

func TestAllianceAdmissionAndLeave(t *testing.T) {
	address, _ := startCPPGameServer(t, "127.0.0.1:0", "SLG_TEAM_ROOMS=2", "SLG_WORLD_HOLD_SECONDS=1")
	world := directWorld(t, address)
	const room, nextRoom = "team-1", "team-2"
	entry := &pb.WorldRequest{Room: room}
	west := world("west", &pb.WorldRequest{Room: room, Alliance: 1}).GetSnapshot()
	if east := world("east", &pb.WorldRequest{Room: room, Alliance: 2}).GetSnapshot(); east.GetYourSeat() == 0 || west.GetYourSeat() == 0 {
		t.Fatalf("missing initial seats: %v / %v", west, east)
	}
	if reply := world("west", &pb.WorldRequest{Room: room, KnownInstance: west.GetInstance(), Order: &pb.MarchOrder{
		CommandId: "expand", TargetTileId: tileAt(west, -1, 0).GetId(), Troops: 20,
	}}); reply.GetResult() != pb.WorldResult_WORLD_RESULT_OK {
		t.Fatalf("could not expand toward the objective: %v", reply)
	}
	deadline := time.Now().Add(12 * time.Second)
	for {
		west = world("west", entry).GetSnapshot()
		if tileAt(west, -1, 0).GetOwner() == west.GetYourPlayer() {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("expansion did not settle: %v", west)
		}
		time.Sleep(60 * time.Millisecond)
	}
	if reply := world("west", &pb.WorldRequest{Room: room, KnownInstance: west.GetInstance(), Order: &pb.MarchOrder{
		CommandId: "objective", TargetTileId: tileAt(west, 0, 0).GetId(), Troops: 20,
	}}); reply.GetResult() != pb.WorldResult_WORLD_RESULT_OK {
		t.Fatalf("could not march to the objective: %v", reply)
	}
	for {
		west = world("west", entry).GetSnapshot()
		if west.GetMatch().GetWinningAlliance() == 1 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatalf("alliance did not win: %v", west)
		}
		time.Sleep(60 * time.Millisecond)
	}
	northEntry := &pb.WorldRequest{Room: room, Alliance: 1}
	if reply := world("north", northEntry); reply.GetResult() != pb.WorldResult_WORLD_RESULT_MATCH_FINISHED || reply.GetSnapshot() != nil {
		t.Fatalf("a late entrant joined the settled match: %v", reply)
	}
	vote := &pb.WorldRequest{Room: room, KnownInstance: west.GetInstance(), Rematch: true}
	if reply := world("west", vote); reply.GetSnapshot().GetInstance() != west.GetInstance() {
		t.Fatalf("the first vote started a rematch: %v", reply)
	}
	if reply := world("east", vote); reply.GetSnapshot().GetInstance() == west.GetInstance() || reply.GetSnapshot().GetMatch().GetWinner() != 0 || len(reply.GetSnapshot().GetPlayers()) != 2 {
		t.Fatalf("the original players could not start a rematch: %v", reply)
	}
	north := world("north", northEntry).GetSnapshot()
	if north.GetYourSeat() == 0 {
		t.Fatal("the next round did not admit the waiting player")
	}
	leave := &pb.WorldRequest{Room: room, LeaveSeat: north.GetYourSeat()}
	otherSession := directWorld(t, address)
	for range 2 {
		if reply := world("north", leave); reply.GetResult() != pb.WorldResult_WORLD_RESULT_OK || !reply.GetLeftRoom() || reply.GetSnapshot() != nil {
			t.Fatalf("leaving and retrying did not release the seat: %v", reply)
		}
	}
	stale := otherSession("north", &pb.WorldRequest{Room: room, KnownInstance: north.GetInstance(), KnownRevision: north.GetRevision()})
	if stale.GetResult() != pb.WorldResult_WORLD_RESULT_SEAT_LOST || stale.GetSnapshot() != nil {
		t.Fatalf("a stale connection reacquired the released seat: %v", stale)
	}
	if reply := otherSession("north", &pb.WorldRequest{Room: room, KnownInstance: north.GetInstance(), Rematch: true}); reply.GetResult() != pb.WorldResult_WORLD_RESULT_SEAT_LOST {
		t.Fatalf("a pending mutation did not report the released seat: %v", reply)
	}
	if reply := world("north", &pb.WorldRequest{Room: nextRoom}); reply.GetSnapshot().GetRoom() != nextRoom || reply.GetSnapshot().GetYourSeat() == 0 {
		t.Fatalf("could not join another room after leaving: %v", reply)
	} else if again := world("north", &pb.WorldRequest{Room: nextRoom, LeaveSeat: reply.GetSnapshot().GetYourSeat()}); !again.GetLeftRoom() {
		t.Fatalf("could not leave second room: %v", again)
	}
	rejoined := world("north", northEntry).GetSnapshot()
	if reply := world("north", leave); reply.GetResult() != pb.WorldResult_WORLD_RESULT_WORLD_CHANGED || reply.GetLeftRoom() ||
		reply.GetSnapshot().GetYourSeat() != rejoined.GetYourSeat() || rejoined.GetYourSeat() == leave.GetLeaveSeat() {
		t.Fatalf("a stale leave released the new seat: %v", reply)
	}
}

func TestAllianceConcurrentAdmission(t *testing.T) {
	address, _ := startCPPGameServer(t, "127.0.0.1:0", "SLG_TEAM_ROOMS=2")
	world := directWorld(t, address)
	rooms := [2]string{"team-1", "team-2"}
	for attempt := range 6 {
		account := "guest" + strconv.Itoa(attempt)
		var replies [2]*pb.WorldReply
		if !t.Run(account, func(t *testing.T) {
			for i, room := range rooms {
				t.Run(room, func(t *testing.T) {
					t.Parallel()
					replies[i] = directWorld(t, address)(account, &pb.WorldRequest{Room: room})
				})
			}
		}) {
			return
		}
		admitted := 0
		for i, reply := range replies {
			if reply.GetSnapshot().GetYourSeat() != 0 {
				admitted++
				other := world(account, &pb.WorldRequest{Room: rooms[1-i]})
				if other.GetResult() != pb.WorldResult_WORLD_RESULT_ROOM_OCCUPIED_ELSEWHERE || other.GetActiveRoom() != rooms[i] {
					t.Fatalf("the other room did not recognize the committed seat: %v", other)
				}
			}
		}
		if admitted != 1 {
			t.Fatalf("expected exactly one room to admit %s: %v", account, replies)
		}
		for i, reply := range replies {
			if seat := reply.GetSnapshot().GetYourSeat(); seat != 0 && !world(account, &pb.WorldRequest{Room: rooms[i], LeaveSeat: seat}).GetLeftRoom() {
				t.Fatalf("could not release the seat for %s in %s", account, rooms[i])
			}
		}
	}
}

func TestAllianceLongWorldIDAndRoomLeaseLossWithMySQL(t *testing.T) {
	db, dsn, id := recoveryDatabase(t)
	id += strings.Repeat("x", 64-len(id))
	teamKey := allianceWorldKey(id, "team-1")
	cleanupRecoveryWorlds(t, db, id, teamKey)
	start := func(rooms string) (string, func()) {
		t.Helper()
		return startCPPGameServer(t, "127.0.0.1:0", "SLG_GAME_MYSQL_DSN="+dsn, "SLG_WORLD_ID="+id, "SLG_TEAM_ROOMS="+rooms)
	}
	address, stop := start("1")
	_, checkReady := startWorldUpstream(t, address)
	world := directWorld(t, address)
	frontier := &pb.WorldRequest{Room: "frontier"}
	team := &pb.WorldRequest{Room: "team-1"}
	solo := world("solo", frontier).GetSnapshot()
	ally := world("ally", team).GetSnapshot()
	if ally.GetYourSeat() == 0 || solo.GetYourSeat() == 0 {
		t.Fatalf("a long world ID did not start both rooms: %v / %v", solo, ally)
	}
	changed, err := db.ExecContext(t.Context(), "UPDATE slg_world_leases SET expires_at=UTC_TIMESTAMP(6) - INTERVAL 1 SECOND WHERE world_id=?", teamKey)
	if err != nil {
		t.Fatal(err)
	}
	if count, err := changed.RowsAffected(); err != nil || count != 1 {
		t.Fatalf("expected one isolated team lease, changed %d: %v", count, err)
	}
	for deadline := time.Now().Add(10 * time.Second); ; time.Sleep(70 * time.Millisecond) {
		if reply := world("ally", team); reply.GetResult() == pb.WorldResult_WORLD_RESULT_ROOM_UNAVAILABLE {
			break
		} else if time.Now().After(deadline) {
			t.Fatalf("team room did not report lease loss: %v", reply)
		}
	}
	if reply := world("solo", frontier); reply.GetResult() != pb.WorldResult_WORLD_RESULT_OK || reply.GetSnapshot().GetYourSeat() != solo.GetYourSeat() {
		t.Fatalf("team lease loss stopped the healthy frontier room: %v", reply)
	}
	if lobby := world("solo", &pb.WorldRequest{ListRooms: true}); len(lobby.GetRooms()) != 3 || lobby.GetRooms()[0].GetUnavailable() || !lobby.GetRooms()[1].GetUnavailable() {
		t.Fatalf("lobby did not isolate the failed room: %v", lobby)
	}
	checkReady()
	assertBlocked := func(world func(string, *pb.WorldRequest) *pb.WorldReply) {
		t.Helper()
		if reply := world("ally", frontier); reply.GetResult() != pb.WorldResult_WORLD_RESULT_ROOM_UNAVAILABLE ||
			reply.GetActiveRoom() != "team-1" || reply.GetSnapshot() != nil {
			t.Fatalf("an unavailable room lost its committed seat reservation: %v", reply)
		}
	}
	assertBlocked(world)
	stop()
	// 隐藏联盟房后，只有 MySQL 归属能挡住重复入房，健康房间仍可接纳其他账号。
	address, stop = start("0")
	world = directWorld(t, address)
	assertBlocked(world)
	if reply := world("visitor", frontier); reply.GetSnapshot().GetYourPlayer() != 2 {
		t.Fatalf("rejected admission blocked a healthy room: %v", reply)
	} else if reply := world("visitor", &pb.WorldRequest{Room: "frontier", LeaveSeat: reply.GetSnapshot().GetYourSeat()}); !reply.GetLeftRoom() {
		t.Fatalf("could not release the visitor's seat: %v", reply)
	}
	stop()
	address, _ = start("1")
	world = directWorld(t, address)
	restored := world("ally", team).GetSnapshot()
	if restored.GetYourSeat() != ally.GetYourSeat() {
		t.Fatalf("restart did not restore the original seat: %v", restored)
	}
	if reply := world("ally", &pb.WorldRequest{Room: "team-1", LeaveSeat: restored.GetYourSeat()}); !reply.GetLeftRoom() {
		t.Fatalf("could not release the recovered seat: %v", reply)
	}
	if reply := world("ally", frontier); reply.GetSnapshot().GetYourPlayer() != 2 {
		t.Fatalf("committing leave did not release the cross-room reservation: %v", reply)
	}
}

func TestAllianceSaveKeyIsolatedFromLiteralWorldIDWithMySQL(t *testing.T) {
	db, dsn, id := recoveryDatabase(t, "team-1")
	literal := id + ":team-1"
	cleanupRecoveryWorlds(t, db, literal)
	legacy, _ := startCPPGameServer(t, "127.0.0.1:0", "SLG_GAME_MYSQL_DSN="+dsn, "SLG_WORLD_ID="+literal)
	if reply := directWorld(t, legacy)("solo", nil); reply.GetSnapshot().GetYourSeat() == 0 {
		t.Fatalf("literal world did not start: %v", reply)
	}
	address, _ := startCPPGameServer(t, "127.0.0.1:0", "SLG_GAME_MYSQL_DSN="+dsn, "SLG_WORLD_ID="+id, "SLG_TEAM_ROOMS=1")
	if reply := directWorld(t, address)("ally", &pb.WorldRequest{Room: "team-1"}); reply.GetSnapshot().GetYourSeat() == 0 {
		t.Fatalf("alliance save collided with the literal world key: %v", reply)
	}
}

func TestAllianceEconomyPersistsWithMySQL(t *testing.T) {
	_, dsn, worldID := recoveryDatabase(t, "team-1")
	start := func() (func(string, *pb.WorldRequest) *pb.WorldReply, func()) {
		t.Helper()
		address, stop := startCPPGameServer(t, "127.0.0.1:0", "SLG_GAME_MYSQL_DSN="+dsn, "SLG_WORLD_ID="+worldID,
			"SLG_TEAM_ROOMS=1", "SLG_WORLD_IDLE_SECONDS=60", "SLG_WORLD_CHECKPOINT_SECONDS=300")
		return directWorld(t, address), stop
	}
	const room, player = "team-1", "settler"
	world, stop := start()
	query := &pb.WorldRequest{Room: room, Alliance: 2}
	first := world(player, query).GetSnapshot()
	if first.GetYourPlayer() != 2 {
		t.Fatalf("wrong seat: %v", first)
	}
	land := tileAt(first, 1, 0).GetId()
	order := &pb.WorldRequest{Room: room, KnownInstance: first.GetInstance(), Order: &pb.MarchOrder{
		CommandId: "settle", TargetTileId: land, Troops: 20,
	}}
	if reply := world(player, order); reply.GetResult() != pb.WorldResult_WORLD_RESULT_OK {
		t.Fatalf("march failed: %v", reply)
	}
	for deadline := time.Now().Add(7 * time.Second); ; time.Sleep(70 * time.Millisecond) {
		if tileAt(world(player, query).GetSnapshot(), 1, 0).GetOwner() == 2 {
			break
		}
		if time.Now().After(deadline) {
			t.Fatal("march did not capture land")
		}
	}
	farm := &pb.WorldRequest{Room: room, KnownInstance: first.GetInstance(), Order: &pb.MarchOrder{
		CommandId: "farm", TargetTileId: land, EconomyAction: pb.EconomyAction_ECONOMY_ACTION_BUILD_FARM,
	}}
	committed := world(player, farm)
	if committed.GetResult() != pb.WorldResult_WORLD_RESULT_OK || !tileAt(committed.GetSnapshot(), 1, 0).GetFarm() {
		t.Fatalf("could not commit farm: %v", committed)
	}
	stop()
	world, _ = start()
	replay := world(player, farm)
	if replay.GetResult() != pb.WorldResult_WORLD_RESULT_OK || !tileAt(replay.GetSnapshot(), 1, 0).GetFarm() ||
		replay.GetSnapshot().GetYourSeat() != first.GetYourSeat() || replay.GetEconomy().GetIncome() != 5 ||
		replay.GetEconomy().GetGrain() < committed.GetEconomy().GetGrain() {
		t.Fatalf("room recovery lost the farm, the seat or its receipt: %v", replay)
	}
}
