#!/usr/bin/env python3

import argparse, glob, json, os, random, re, shutil, signal, \
    socket, struct, subprocess, sys, tempfile, threading, time
from datetime import datetime
from datetime import timedelta as timedelta
from pathlib import Path
import paho.mqtt.client as mqtt
from dataclasses import dataclass

@dataclass(frozen=True)
class Constants:
    ROOT_NAMES = ['Brynn', 'Ariela', 'Kati', 'Eric']
    # Second elems must add to 100
    INVITE_HOW_PCTS = (('OutOfApp', 34), ('Internal', 33), ('KnownPlayer', 33))
    NDEVS_PCTS = ((2, 75), (3, 15), (4, 10))
    # Second elems need not add to 100, e.g. if not all games should rematch
    REMATCH_PCTS = (('Standalone', 100), ('Host', 100), ('Guest', 100))
    SHOW_PARENT: bool = True
    ROS = ['same', 'low_score_first', 'high_score_first', 'juggle',]
    PHONE_FILE = 'phone.txt'

g_CONSTS = Constants()

# These must correspond to what the linux app is looking for in roFromStr()
gErr = None
gGamesMade = 0
g_LOGFILE = None
g_SHOW_PARENT = False
g_STATEDIR = None

gIsTermux = bool(os.environ.get('TERMUX_VERSION'))
gDevCount = 0
gEvent = threading.Event()
gLock = threading.RLock()

gTickCount = 0

# MQTT connection test stuff
gMQTTConnState = dict(
    canWork = True,
    client = None,
    connLock = threading.RLock(),
    lastSend = None,
    # topic needs to match what's in /etc/mosquitto/acl_file
    topic = f'{os.path.splitext(os.path.basename(sys.argv[0]))[0]}/connTest/{os.getpid()}',
)

def log(args, msg):
    now = datetime.strftime(datetime.now(), '%X.%f')
    msg = f'{now} {msg}'
    if args.VERBOSE:
        print(msg)
    global g_LOGFILE
    if g_LOGFILE:
        print(msg, file=g_LOGFILE)
        g_LOGFILE.flush()

# Given in ratios a list of tuples, assume the second elements
# together add to 100 or less: each expresses a percent of the time
# its tuple should be selected.
def pickFromRatios(ratios, valsStr):
    asInts = [int(val) if val else 0 for val in valsStr.split(':')]

    rnum = random.randrange(0, 100)
    result = None

    for ii in range(0, len(ratios)):
        pct = asInts[ii] if ii < len(asInts) else 0
        if rnum < pct:
            result = ratios[ii][0]
            break
        rnum -= pct
    return result

def makeNames(nDevs):
    rootNames = g_CONSTS.ROOT_NAMES
    names = rootNames[:nDevs]
    for ii in range(len(names), nDevs):
        newName = f'{rootNames[ii%len(g_ROOT_NAMES)]}{ii//len(rootNames):02}'
        names += [newName]
    return names

def chooseNames(nPlayers):
    players = g_CONSTS.ROOT_NAMES[:]
    result = []
    for ii in range(nPlayers):
        indx = random.randrange(0, len(players))
        result.append(players.pop(indx))
    return result

class GameInfo():
    def __init__(self, device, gid, rematchLevel, parent, rematchOrder, dupMode):
        self.device = device
        self.gid = gid
        self.dupMode = dupMode
        self.state = {}
        assert isinstance(rematchLevel, int)
        self.rematchLevel = rematchLevel
        self.parent = parent
        self.rematchOrder = rematchOrder

    def setGid(self, gid):
        # set only once!
        assert 8 == len(gid) and not self.gid
        self.gid = gid

    def gameOver(self):
        return self.state.get('gameOver', False)

    def getDevice(self): return self.device

    def __str__(self):
        result = f'gid: {self.gid}'
        if self.parent: result += f', {{{self.parent}}}'
        if self.rematchOrder: result += f', ro: {self.rematchOrder}'
        return result

class GuestGameInfo(GameInfo):
    def __init__(self, device, gid, rematchLevel, parent, rematchOrder, dupMode):
        super().__init__(device, gid, rematchLevel, parent, rematchOrder, dupMode)

class SoloGameInfo(GameInfo):
    def __init__(self, device, nRobots=0, **kwargs):
        super().__init__(device, kwargs.get('gid'), kwargs.get('rematchLevel'),
                         kwargs.get('parent'), kwargs.get('rematchOrder'),
                         kwargs.get('dupMode', False))
        self.nRobots = nRobots  # only matters for creating games, not rematching
        global gGamesMade
        gGamesMade += 1

class HostGameInfo(GameInfo):
    def __init__(self, device, guestNames, **kwargs):
        super().__init__(device, kwargs.get('gid'), kwargs.get('rematchLevel'),
                         kwargs.get('parent'), kwargs.get('rematchOrder'),
                         kwargs.get('dupMode', False))
        self.guestNames = guestNames
        self.needsInvite = kwargs.get('needsInvite', True)
        self.orderedPlayers = None
        self.wordlist = None
        global gGamesMade
        gGamesMade += 1

    def haveOrder(self): return self.orderedPlayers is not None

    def setOrder(self, orderedPlayers): self.orderedPlayers = orderedPlayers

    def __str__(self):
        result = f'gid: {self.gid}'
        if self.parent: result += f', {{{self.parent}}}'
        if self.rematchOrder: result += f', ro: {self.rematchOrder}'
        result += f', guests: {self.guestNames}'
        return result

class GameStatus():
    _statuses = None
    _prevLines = []
    _lastChange = gTickCount
    _tileCount = 0
    lastPrinted = {}

    def __init__(self, gid):
        self.gid = gid
        self.players = []
        self.allOver = True
        self.hostPlayerName = None
        self.hostName = None
        self.isSolo = False
        game = Device.getHostGame(gid) or Device.getSoloGame(gid)
        parent = game.parent
        self.parentGid = parent and parent.gid or ' ' * 8

    def harvest(self, dev, isSolo):
        # Sending lots of bogus invitations gets duplicates here
        if not dev.hostName in self.players:
            self.players.append(dev.hostName)
        self.allOver = self.allOver and dev.gameOver(self.gid)
        self.isSolo = isSolo

    def sortPlayers(self):
        game = Device.getHostGame(self.gid)
        orderedPlayers = isinstance(game, HostGameInfo) and game.orderedPlayers
        if orderedPlayers:
            assert len(orderedPlayers) == len(self.players)
            self.players = orderedPlayers
            self.hostName = game.getDevice().hostName

    @staticmethod
    def _addGid(gid, results):
        if not gid in results:
            game = Device.getHostGame(gid) or Device.getSoloGame(gid)
            parent = game.parent
            if parent:
                GameStatus._addGid(parent.gid, results)
                index = results.index(parent.gid)
                results.insert(index+1, gid)
            else:
                results.append(gid)

    @staticmethod
    def gidsByAncestry():
        """Return a list of gids where each gid is always followed by
        its (rematch) children

        """
        result = []
        for gid in GameStatus._statuses.keys(): GameStatus._addGid(gid, result)
        return result

    @staticmethod
    def noteLastPrinted():
        for gid in GameStatus._statuses.keys():
            status = GameStatus._statuses[gid]
            GameStatus.lastPrinted[gid] = status.allOver

    # Build a gid->status map for each game, querying each device in
    # the game for details
    @staticmethod
    def makeAll():
        GameStatus._tileCount = 0
        statuses = {}
        for dev in Device.getAll():
            for game in dev._allGames():
                gid = game.gid
                if gid:
                    assert 8 == len(gid) # here
                    isSolo = isinstance(game, SoloGameInfo)
                    if not gid in statuses: statuses[gid] = GameStatus(gid)
                    statuses[gid].harvest(dev, isSolo)

        for status in statuses.values():
            status.sortPlayers()

        GameStatus._statuses = statuses

    @staticmethod
    def summary():
        now = datetime.strftime(datetime.now(), '%H:%M:%S')
        count = sum([1 for one in GameStatus._statuses.values() if one.allOver])
        return (f'{now}; {GameStatus._tileCount} tiles; '
                f'{len(GameStatus._statuses)} games; {count} finished'
                )

    @staticmethod
    def numLines():
        maxPlayers = 0
        for status in GameStatus._statuses.values():
            nPlayers = len(status.players)
            if nPlayers > maxPlayers: maxPlayers = nPlayers
        maxPlayers += 1
        if g_SHOW_PARENT: maxPlayers += 1
        return maxPlayers

    # For all games, print the proper line of status for that game in
    # exactly 8 chars
    @staticmethod
    def line(lineNo, gids):
        results = []
        for gid in gids:
            status = GameStatus._statuses[gid]
            line = ''

            if lineNo == 0:
                line = gid
            elif lineNo == 1 and g_SHOW_PARENT:
                line = status.parentGid
            else:
                playerIndex = lineNo - 1
                if g_SHOW_PARENT: playerIndex -= 1
                if playerIndex < len(status.players) and not GameStatus.lastPrinted.get(gid, False):
                    player = status.players[playerIndex]
                    game = Device._devs.get(player).gameFor(gid)
                    if status.isSolo: hostMarker = 's'
                    elif isinstance(game, HostGameInfo): hostMarker = '*'
                    else: hostMarker = ' '
                    gameState = game.state
                    if gameState:
                        initial = GameStatus._abbrev(player)
                        if gameState.get('gameOver', False):
                            initial = initial.lower()
                            arg3 = gameState.get('nPending', 0)
                        else:
                            arg3 = gameState.get('nTiles')
                            if arg3 > 0: GameStatus._tileCount += arg3
                        arg3 = 0 <= arg3 and f'{arg3: 3}' or '-'.rjust(3)
                        line = f'{hostMarker}{initial:3}{arg3}'
            results.append(line.center(len(gid)))

        return ' '.join(results)

    @staticmethod
    def _abbrev(name):
        for base in g_CONSTS.ROOT_NAMES:
            if name.startswith(base):
                return name[0] + name.strip(base)

class Device():
    _devs = {}
    _logdir = None
    _nextChatID = 0
    _kps = {}
    _stats = None

    @staticmethod
    def setup():
        assert g_STATEDIR
        Device._logdir = g_STATEDIR

    def __init__(self, args, hostName):
        with gLock:
            global gDevCount
            gDevCount += 1

        self.launchLock = threading.RLock()
        self.args = args
        self.app = None
        self.endTime = None
        self.needsConvert = False
        self.mqttDevID = None
        self.smsNumber = None
        if args.WITH_SMS:
            assert g_STATEDIR
            phoneFile = Path(g_STATEDIR, g_CONSTS.PHONE_FILE)
            assert phoneFile.exists()
            with open(phoneFile, 'r') as fil:
                prefix = fil.readline().rstrip("\n")
                self.smsNumber = f'{hostName}_phone_{prefix}'
        self.hostName = hostName
        self.hostedGames = []       # array of HostGameInfo for each game I host
        self.guestGames = []
        self.script = f'{Device._logdir}/{hostName}.sh'
        self.dbName = f'{Device._logdir}/{hostName}.db'
        self.logfile = f'{Device._logdir}/{hostName}_log.txt'
        self.cmdSocketName = f'{Device._logdir}/{hostName}.sock'
        self._keyCur = 10000 * (1 + g_NAMES.index(hostName))
        self._checkScript()
        self.thread = None

    def start(self):
        self.thread = threading.Thread(target = self.run)
        self.thread.start()

    def run(self):
        # print(f'{self}.run() called')
        # Setup device
        assert self.thread == threading.current_thread()
        self.launchIfNot()
        time.sleep(1)
        if self.args.WITH_MQTT: self.setDevID()
        self.makeHostGames()
        self.quit()

        # Now run until all games are done
        while not gErr and not self.finished():
            self.step()

        self.quit()

        with gLock:
            global gDevCount
            gDevCount -= 1
        gEvent.set()
        # print(f'{self}.run() DONE')

    def _getApp(self):
        # first time?
        if not self.app:
            pct = random.randrange(0,100)
            if pct < self.args.OLD_START_PCT:
                self.app = self.args.APP_OLD
            else:
                self.app = self.args.APP_NEW
        # upgrade time?
        elif not self.app == self.args.APP_NEW:
            pct = random.randrange(0,100)
            if pct < self.args.UPGRADE_PCT:
                self._log('upgrading app')
                self.app = self.args.APP_NEW
                self.needsConvert = True
        return self.app

    def stats(self): return self._stats

    # called to launch app. Runs as long as app does
    def _launchProc(self):
        assert not self.endTime
        now = datetime.now()
        self.endTime = now + timedelta(seconds = self.args.MIN_APP_LIFE)
        args = [ self.script, '--close-stdin', '--skip-user-errors' ]
        if not self.args.USE_GTK: args.append('--curses')
        if not self.args.NO_SKIP_CLEANUP: args.append('--skip-cleanup')

        env = os.environ.copy()
        env['APP'] = self._getApp()

        with open( self.logfile, 'a' ) as logfile:
            subprocess.run(args, env=env, stdout = subprocess.DEVNULL,
                           stderr = logfile, universal_newlines = True)
        # self._log('_launchProc() (in thread): subprocess FINISHED')
        os.unlink(self.cmdSocketName)
        self._log(f'app (thread) ran for {datetime.now() - now}')
        # print(f'app (thread) ran for {datetime.now() - now}')
        self.endTime = None

    def launchIfNot(self):
        with self.launchLock:
            if not self.endTime:
                self.appThread = threading.Thread(target = self._launchProc)
                self.appThread.isDaemon = True
                self.appThread.start()

                counter = 0
                while not self.endTime or not os.path.exists(self.cmdSocketName):
                    time.sleep(0.2)
                    counter += 1
                    if 0 == counter % 100: print(f'{self} hung?')

    def moveOne(self):
        moved = False
        gids = [game.gid for game in self._allGames() if not self.gameOver(game.gid)]
        random.shuffle(gids)
        for gid in gids:
            tryTrade = random.randrange(0, 100) < self.args.TRADE_PCT
            response = self._sendWaitReply('moveIf', gid=gid, tryTrade=tryTrade)
            moved = response.get('success', False)
            if moved:
                response = self._sendWaitReply('getKPs', gid=gid)
                self.checkKPs(response.get('kps'))
                break
        return moved

    def sendChat(self):
        success = False
        games = self._allGames()
        if games and random.randrange(0, 100) < self.args.CHAT_PCT:
            game = random.choice(games)
            if self.gameOver(game.gid) or isinstance(game, SoloGameInfo):
                pass
            else:
                response = self._sendWaitReply('sendChat', gid=game.gid,
                                               msg=Device.nextChatMsg(self.hostName))
                success = response.get('success', False)
        return success

    def postUndo(self):
        success = False
        if random.randrange(0, 1000) < self.args.UNDO_PCT:
            gid = self._pickGid()
            if gid:
                response = self._sendWaitReply('undoMove', gid=gid)
                success = response.get('success', False)
        return success

    def postResign(self):
        success = False
        if random.randrange(0, 1000) < self.args.RESIGN_PCT:
            gid = self._pickGid()
            if gid:
                response = self._sendWaitReply('resign', gid=gid)
                success = response.get('success', False)
        return success

    def checkKPs(self, kps):
        if kps:
            for kp in kps:
                name = kp.get('name')
                addr = Device._kps.get(name)
                if not addr:
                    addr = {}
                    Device._kps[name] = addr

                for key in ['devID', 'phone']:
                    val = kp.get(key)
                    if val:
                        if not key in addr: addr[key] = val
                        elif addr[key] != val:
                            self._log(f'checkKPs(): key: {key}; {addr[key]} != {val}')
                            print(f'checkKPs(): key: {key}; {addr[key]} != {val}')
                            assert False

    def _pickGid(self):
        result = None
        gids = [game.gid for game in self._allGames()]
        if gids:
            random.shuffle(gids)
            result = gids[0]
        return result

    def _sendWaitReply(self, cmd, **kwargs):
        self.launchIfNot()

        client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        while True:
            try:
                client.connect(self.cmdSocketName)
                break
            except: time.sleep(0.2)

        key = self._nextKey()
        params = [{'cmd': cmd, 'key': key, 'args': {**kwargs}}]
        payload = json.dumps(params).encode()
        client.sendall(payload)

        # # Receive a response from the server
        # print(f'_sendWaitReply({cmd}): calling recv()')
        try:
            buf = bytes()
            bufLen = 4 * 1024
            while True:
                cur = client.recv(bufLen)
                if not cur: break
                buf += cur
                if len(cur) < bufLen: break
            response = buf.decode()
            # print(f'_sendWaitReply({cmd}): recv => {response}')
            response = json.loads(response)
            self._log(f'_sendWaitReply({cmd}, {kwargs}): recv => {response}')
            assert 1 == len(response)
            response = response[0]
            assert response.get('key') == key
            assert response.get('cmd') == cmd
            response = response.get('response')
        except Exception as ex:
            response = {'success': False}
            self._log(f'_sendWaitReply(cmd: {cmd}): exception: {ex}')

        client.close()
        return response

    def _nextKey(self):
        self._keyCur += 1
        return self._keyCur

    def setDevID(self):
        response = self._sendWaitReply('getMQTTDevID')
        mqttDevID = response and response.get('mqtt')
        if mqttDevID:
            self.mqttDevID = mqttDevID
        else:
            printError('no mqtt or no response')

    def makeHostGames(self):
        args = self.args
        for game in self.hostedGames:
            game.wordlist = random.choice(args.DICTS)
            isSolo = isinstance(game, SoloGameInfo)
            nPlayers = 1 + (isSolo and game.nRobots or len(game.guestNames))
            hostPosn = random.randrange(0, nPlayers)
            traySize = 0 == args.TRAY_SIZE and random.randrange(7, 10) or args.TRAY_SIZE
            boardSize = random.choice(range(args.BOARD_SIZE_MIN, args.BOARD_SIZE_MAX+1, 2))
            allowSub7 = random.randrange(0, 100) < self.args.SUB7_TRADES_PCT
            timerSeconds = self.args.TIMER_SECS
            response = self._sendWaitReply('makeGame', nPlayers=nPlayers,
                                           hostPosn=hostPosn, dict=game.wordlist,
                                           boardSize=boardSize, traySize=traySize,
                                           isSolo=isSolo, allowSub7=allowSub7,
                                           dupMode=game.dupMode,timerSeconds=timerSeconds)
            newGid = response.get('newGid')
            if newGid:
                game.setGid(newGid)

    # This is the heart of things. Do something as long as we have a
    # game that needs to run.
    def step(self):
        assert self.thread == threading.current_thread()
        # self._log(f'step() called for {self}')
        stepped = False
        for game in self.hostedGames:
            if isinstance(game, HostGameInfo) and game.needsInvite:
                self.invite(game)
                stepped = True
                break

        if not stepped:
            if not self.endTime:
                self.launchIfNot()
            elif datetime.now() > self.endTime:
                self.rematchOrQuit()
            elif self.needsConvert and self.sendConvert():
                pass
            elif self.sendChat():
                pass
            elif self.postUndo():
                pass
            elif self.postResign():
                pass
            elif self.moveOne():
                pass
            else:
                # self._log('sleeping with {} to go'.format(self.endTime-now))
                time.sleep(0.5)
            stepped = True

    # I may be a guest or a host in this game. Rematch works either
    # way. But how I figure out the other players differs.
    def rematch(self, game):
        gid = game.gid
        rematchOrder = self.figureRematchOrder()
        newGid = self._sendWaitReply('rematch', gid=gid, rematchOrder=rematchOrder) \
                     .get('newGid')
        if newGid:
            guests = Device.playersIn(gid)
            guests.remove(self.hostName)
            self._log(f'rematch: new host: {self.hostName}; '
                      f'new guest[s]: {guests}, gid: {newGid}')

            rematchLevel = game.rematchLevel - 1
            assert rematchLevel >= 0 # fired

            dupMode = game.dupMode
            if isinstance(game, SoloGameInfo):
                newGame = SoloGameInfo(self, rematchLevel=rematchLevel, gid=newGid,
                                       parent=game, rematchOrder=rematchOrder,
                                       dupMode=dupMode)
            else:
                newGame = HostGameInfo(self, guests, needsInvite=False, gid=newGid,
                                       rematchLevel=rematchLevel, parent=game,
                                       rematchOrder = rematchOrder,
                                       dupMode=dupMode)

            self.hostedGames.append(newGame)
            for guest in guests:
                Device.getForPlayer(guest) \
                      .expectInvite(newGid, rematchLevel, gid, rematchOrder,
                                    dupMode=dupMode)

    # inviting means either causing host to send an in-game invitation
    # (the way rematch works) or causing guest to register (as happens
    # when email or SMS is used for invitations.)
    def invite(self, game):
        how = pickFromRatios(g_CONSTS.INVITE_HOW_PCTS, self.args.INVITE_PCTS)
        if how == 'OutOfApp':
            self.inviteOutOfApp(game)
        elif how == 'Internal':
            self.inviteInApp(game)
        elif how == 'KnownPlayer':
            self.inviteKP(game)
        else:
            print(f'unexpected how: {how}')

    def inviteOutOfApp(self, game):
        # For each invitee, we need to make sure it exists, launch it,
        # and then send it the equivalent of an emailed invitation.

        nPlayersT = 1 + len(game.guestNames)
        gotAll = True
        for name in game.guestNames:
            gotOne = False
            addr = self._mkAddr(self)
            if addr:
                invitee = Device.getForPlayer(name)

                invitee.launchIfNot()
                response = invitee._sendWaitReply('inviteRcvd', gid = game.gid,
                                                  nPlayersT = nPlayersT,
                                                  dict = game.wordlist, addr = addr,
                                                  dupMode = game.dupMode)
                if response['success']:
                    invitee.expectInvite(game.gid, game.rematchLevel,
                                         dupMode=game.dupMode)
                    gotOne = True
            if not gotOne: gotAll = False

        game.needsInvite = not gotAll

    def inviteInApp(self, game):
        remotes = []
        guestDevs = []
        useRandomDevID = random.randrange(0, 100) < self.args.BAD_INVITE_PCT
        for ii in reversed(range(len(game.guestNames))):
            guestDev = Device.getForPlayer(game.guestNames[ii])
            guestDevs.append(guestDev)

            addr = self._mkAddr(guestDev, useRandomDevID)
            if addr: remotes.append({'addr': addr})
            else: break

        if len(remotes) == len(game.guestNames):
            response = self._sendWaitReply('invite', gid=game.gid,
                                           remotes=remotes)
            if response['success']:
                for guestDev in guestDevs:
                    guestDev.expectInvite(game.gid, game.rematchLevel,
                                          dupMode=game.dupMode)
                game.needsInvite = useRandomDevID
        else: self._log(f'inviteInApp(): unable to invite for game {game}')

    def inviteKP(self, game):
        response = self._sendWaitReply('invite', gid=game.gid,
                                       kps=game.guestNames)
        if response['success']:
            for name in game.guestNames:
                Device.getForPlayer(name).expectInvite(game.gid, game.rematchLevel,
                                                       dupMode=game.dupMode)
            game.needsInvite = False

    def _mkAddr(self, dev, useRandomDevID=False):
        addr = {}
        if self.args.WITH_MQTT:
            if useRandomDevID:
                mqttAddr = f'{random.randint(1, 0x7FFFFFF):016X}'
            else:
                mqttAddr = dev.mqttDevID
            if mqttAddr: addr['mqtt'] = mqttAddr
        if self.args.WITH_SMS: addr['sms'] = dev.smsNumber
        return addr

    def expectInvite(self, gid, rematchLevel, parent=None, rematchOrder = None,
                     dupMode = False):
        guest = GuestGameInfo(self, gid, rematchLevel, parent, rematchOrder, dupMode)
        self.guestGames.append(guest)
        self.launchIfNot()

    def figureRematchOrder(self):
        ro = self.args.REMATCH_ORDER
        if not ro: ro = random.choice(g_CONSTS.ROS)
        return ro

    # Return true only if all games I host are finished on all devices.
    # But: what about games I don't host? For now,  let's make it all
    # games!
    def finished(self):
        allGames = self._allGames()
        isFinished = 0 < len(allGames)
        for game in allGames:
            if not isFinished: break
            peers = Device.devsWith(game.gid)
            for dev in peers:
                isFinished = dev.gameOver(game.gid)
                if not isFinished: break
        # if isFinished: self._log('finished() => {}'.format(isFinished))
        return isFinished

    def gameOver(self, gid):
        result = False
        """Is the game is over for *this* device"""
        gameState = self.gameFor(gid).state
        if gameState:
            result = gameState.get('gameOver', False) and 0 == gameState.get('nPending', 1)
        # if result: self._log('gameOver({}) => {}'.format(gid, result))
        return result

    # this device is stalled if none of its unfinshed games has
    # changed state in some interval
    def stalled(self):
        return False

    def _allGames(self):
        return self.hostedGames + self.guestGames

    def haveGame(self, gid):
        withGid = [game for game in self._allGames() if gid == game.gid]
        return 0 < len(withGid)

    def gameFor(self, gid):
        for game in self._allGames():
            if gid == game.gid:
                return game

    def rematchOrQuit(self):
        assert self.thread == threading.current_thread()
        if self.endTime:
            gids = [game.gid for game in self._allGames() if not self.gameOver(game.gid)]

            orders = []
            for gid in gids:
                game = Device.getHostGame(gid)
                if game and not game.haveOrder():
                    orders.append(gid)

            # PENDING. Don't print this, but include in summary on exit
            response = self._sendWaitReply('stats')
            self._addStats(response)

            response = self \
                ._sendWaitReply('getStates', gids=gids, orders=orders)

            for order in response.get('orders', []):
                gid = order.get('gid')
                game = Device.getHostGame(gid)
                assert isinstance(game, HostGameInfo) # firing
                game.setOrder(order.get('players'))

            anyRematched = False
            for obj in response.get('states', []):
                game = self.gameFor(obj.get('gid'))
                game.state = obj

                # if game.gameOver() and 0 < game.rematchLevel and self._rematchAllowed(game) :
                if not game.gameOver():
                    # self._log("game not over")
                    pass
                elif 0 >= game.rematchLevel:
                    # self._log("rematch level 0")
                    pass
                elif not self._rematchAllowed(game):
                    # self._log("rematch not allowed")
                    pass
                else:
                    self.rematch(game)
                    anyRematched = True
                    game.rematchLevel = 0 # so won't be used again

            if not anyRematched:
                assert self.thread == threading.current_thread()
                # print('rematchOrQuit(): going for lock')
                with self.launchLock:
                    response = self._sendWaitReply('quit')
                    if response.get('success'):
                        self.waitDone()

    def sendConvert(self):
        response = self._sendWaitReply('convert', all=True)
        success = response.get('success')
        if success: self.needsConvert = False
        return success

    def quit(self):
        assert self.thread == threading.current_thread()
        if self.endTime:
            allGames = self._allGames()
            gids = [game.gid for game in allGames if not self.gameOver(game.gid)]
            response = self._sendWaitReply('quit', gids=gids)

            for obj in response.get('states', []):
                self.gameFor(obj.get('gid')).state = obj

            self.waitDone()

    def waitDone(self):
        # wait for the thing to actually die
        with self.launchLock:
            if appThread := self.appThread:
                appThread.join()
                self.appThread = None
            assert gErr or not self.endTime

    def _rematchAllowed(self, game):
        pcts = [int(val) if val else 0 for val in self.args.REMATCH_PCTS.split(':')] # here
        if isinstance(game, HostGameInfo):
            pct = pcts[1]
        elif isinstance(game, GuestGameInfo):
            pct = pcts[2]
        else:
            pct = pcts[0]

        result = random.randrange(0, 100) < pct
        # print('_rematchAllowed({}) => {} (pct={})'.format(game, result, pct))
        return result

    def _addStats(self, stats):
        stats = stats.get('stats').get('stats')
        if stats and self._stats:
            for key in stats.keys():
                if key in self._stats:
                    if not self._stats[key] <= stats[key]:
                        self._log(f"_addStats(): self key: {self._stats[key]}; stats key: {stats[key]}")
        self._stats = stats

    def _checkScript(self):
        assert os.path.exists(self.args.APP_NEW)

        scriptArgs = ['exec']     # without exec means terminate() won't work
        if self.args.VALGRIND:
            scriptArgs += ['valgrind']
            # args += ['--leak-check=full']
            # args += ['--track-origins=yes']

        scriptArgs.append('"${APP}"')

        scriptArgs += '--db', self.dbName, '--skip-confirm'
        scriptArgs += '--localName', self.hostName
        scriptArgs += '--cmd-socket-name', self.cmdSocketName

        if self.args.WITH_MQTT:
            scriptArgs += [ '--mqtt-port', self.args.MQTT_PORT, ]
            if self.args.MQTT_HOST: scriptArgs += [ '--mqtt-host', self.args.MQTT_HOST ]
        else:
            scriptArgs += [ '--skip-mqtt-add' ]

        if self.args.WITH_SMS:
            datadir = f'{tempfile.gettempdir()}/.smsdata'
            try: os.mkdir(datadir)
            except: None
            scriptArgs += [ '--sms-number', self.smsNumber ]
            scriptArgs += [ '--sms-datadir', datadir ]
        if not self.args.WITH_BT:
            scriptArgs += [ '--disable-bt' ]

        scriptArgs += ['--board-size', '15', '--sort-tiles']

        # useDupeMode = random.randint(0, 100) < self.args.DUP_PCT
        # if not useDupeMode: scriptArgs += ['--trade-pct', self.args.TRADE_PCT]
            
        # if self.devID: args.extend( ' '.split(self.devID))
        scriptArgs += [ '$*' ]

        with open( self.script, 'w' ) as fil:
            fil.write('#!/bin/bash\n' )
            fil.write(f'APP="${{APP:-{self.args.APP_NEW}}}"\n')
            fil.write(' '.join([str(arg) for arg in scriptArgs]) + '\n')
        os.chmod(self.script, 0o755)

    @staticmethod
    def printStatus(statusSteps, noPrint):
        GameStatus.makeAll()

        gids = GameStatus.gidsByAncestry()
        lines = [GameStatus.line(ii, gids) for ii in range(GameStatus.numLines())]
        GameStatus.noteLastPrinted()
        now = datetime.now()
        if lines == GameStatus._prevLines:
            since = gTickCount - GameStatus._lastChange
            noPrint or print(f'No change in {since}s')
        else:
            if not noPrint:
                print(GameStatus.summary())
                for line in lines: print(line)
            GameStatus._prevLines = lines
            GameStatus._lastChange = gTickCount
        return GameStatus._lastChange

    @staticmethod
    def deviceFor(args, hostName):
        dev = Device._devs.get(hostName)
        if not dev:
            dev = Device(args, hostName)
            Device._devs[hostName] = dev
        return dev

    @staticmethod
    def playersIn(gid):
        return [dev.hostName for dev in Device.devsWith(gid)]

    @staticmethod
    def printLiveGames():
        left = []
        for dev in Device.getAll():
            for game in dev._allGames():
                if not game.gameOver() and not isinstance(game, GuestGameInfo):
                    left.append(f'game: {{{game}}}')
        print(f'{len(left)} games left: ...')
        print('\n'.join(left))

    @staticmethod
    # return all devices (up to 4 of them) that are host or guest in a
    # game with <gid>"""
    def devsWith(gid):
        result = [dev for dev in Device._devs.values() if dev.haveGame(gid)]
        return result

    @staticmethod
    def getAll():
        return [dev for dev in Device._devs.values()]

    @staticmethod
    def getForPlayer(player):
        result = None
        for dev in Device.getAll():
            # print('getForPlayer(); found {}'.format(dev.hostName))
            if dev.hostName == player:
                result = dev
                break
        assert result
        return result

    @staticmethod
    def getHostGame(gid):
        devs = Device.devsWith(gid)
        for dev in devs:
            game = dev.gameFor(gid)
            if isinstance(game, HostGameInfo):
                return game
        return None

    @staticmethod
    def getSoloGame(gid):
        for dev in Device.devsWith(gid):
            game = dev.gameFor(gid)
            if isinstance(game, SoloGameInfo):
                return game
        return None

    def addSoloGame(self, nRobots, dupMode):
        self.hostedGames \
            .append(SoloGameInfo(self, nRobots,
                                 rematchLevel=self.args.REMATCH_LEVEL,
                                 dupMode=dupMode))

    def addGameWith(self, guests, dupMode):
        self.hostedGames.append(HostGameInfo(self, guests, needsInvite=True,
                                             rematchLevel=self.args.REMATCH_LEVEL,
                                             dupMode=dupMode))
        for guest in guests:
            Device.deviceFor(self.args, guest)    # in case this device never hosts

    def _log(self, msg):
        try: log(self.args, f'{self.hostName}: {msg}')
        except Exception as ex:
            print(f'got exception {ex} printing msg {msg} for {self.hostName}')

    def __str__(self):
        result = ( f'host: {self.hostName}, devID: {self.mqttDevID}, '
                   f'with {len(self.hostedGames)+len(self.guestGames)} games: '
                  )
        result += '{' + ', '.join([f'{game}' for game in self._allGames()]) + '}'
        result += f' running={self.endTime is not None}'
        return result

    @staticmethod
    def nextChatMsg(sender):
        Device._nextChatID += 1
        return f'chat msg {Device._nextChatID}: Hi, this is {sender}'

def openOnExit(args):
    devs = Device.getAll()
    for dev in devs:
        appargs = [args.APP_NEW, '--db', dev.dbName]
        if args.WITH_MQTT: appargs += [ '--mqtt-port', args.MQTT_PORT, ]
        if args.MQTT_HOST: appargs += ['--mqtt-host', args.MQTT_HOST, ]
        subprocess.Popen([str(arg) for arg in appargs], stdout = subprocess.DEVNULL,
                         stderr = subprocess.DEVNULL, universal_newlines = True)

def countCores(args):
    count = 0
    if args.CORE_PAT:
        count = len( glob.glob(args.CORE_PAT) )
    elif args.CORECTL_PAT:
        result = subprocess.run(
            ["coredumpctl", "list", "--json=short", "--no-pager", args.CORECTL_PAT],
            capture_output=True,
            text=True,
        )
        # Exit code 1 with empty stdout means 0 coredumps exist
        if result.returncode != 0 or not result.stdout.strip():
            count = 0
        else:
            dumps = json.loads(result.stdout)
            count = len(dumps)
    # print(f'countCores() => {count}')
    return count

# We will build one Device for each player in the set of games, and
# prime each with enough information that when we start running them
# they can invite each other.
def build_devs(args):
    global g_NAMES
    g_NAMES = makeNames(args.NDEVS)
    for ii in range(args.NGAMES):
        nPlayers = pickFromRatios(g_CONSTS.NDEVS_PCTS, args.DEVS_COUNTS)
        players = chooseNames(nPlayers)
        host = players[0]
        guests = players[1:]

        dev = Device.deviceFor(args, host)
        dupMode = random.randrange(0, 100) < args.DUP_MODE_PCT
        if random.randrange(0, 100) < args.SOLO_PCT:
            dev.addSoloGame(len(guests), dupMode)
        else:
            dev.addGameWith(guests, dupMode)

    return Device.getAll()

def mkParser():
    # formatter_class gets us (default=<something>) added to help, but
    # only if help= is present
    parser = argparse \
        .ArgumentParser(formatter_class = argparse.ArgumentDefaultsHelpFormatter)

    parser.add_argument('--status-steps', dest = 'STATUS_STEPS', type = int, default = 20,
                        help = 'how many steps between status dumps (matters only if not --debug)')

    parser.add_argument('--chat-pct', dest = 'CHAT_PCT', type = int, default = 5,
                        help = 'odds of sending a chat message')

    parser.add_argument('--app-new', dest = 'APP_NEW', default = './obj_linux_memdbg/xwords',
                        help = 'the app we\'ll use')
    parser.add_argument('--app-old', dest = 'APP_OLD', default = './obj_linux_memdbg/xwords',
                        help = 'the app we\'ll upgrade from')
    parser.add_argument('--old-start-pct', dest = 'OLD_START_PCT', default = 90, type = int,
                        help = 'odds of starting with the old app, 0 <= n < 100')
    parser.add_argument('--upgrade-pct', dest = 'UPGRADE_PCT', default = 5, type = int,
                        help = 'odds of upgrading at any launch, 0 <= n < 100')

    parser.add_argument('--solo-pct', dest = 'SOLO_PCT', default = 20, type = int,
                        help = 'odds a game will be standalone')

    parser.add_argument('--num-games', dest = 'NGAMES', type = int, default = 1, help = 'number of games')
    parser.add_argument('--num-devs', dest = 'NDEVS', type = int, default = len(g_CONSTS.ROOT_NAMES), help = 'number of devices')
    parser.add_argument('--timeout-mins', dest = 'TIMEOUT_MINS', default = 10000, type = int,
                        help = 'minutes after which to timeout')
    parser.add_argument('--nochange-secs', dest = 'NO_CHANGE_SECS', default = 45, type = int,
                        help = 'seconds without change after which to timeout')
    # parser.add_argument('--log-root', dest='LOGROOT', default = '.', help = 'where logfiles go')
    # parser.add_argument('--dup-packets', dest = 'DUP_PACKETS', default = False, action = 'store_true',
    #                     help = 'send all packet twice')
    # parser.add_argument('--phonies', dest = 'PHONIES', default = -1, type = int,
    #                     help = '0 (ignore), 1 (warn)) or 2 (lose turn); default is pick at random')
    # parser.add_argument('--make-phony-pct', dest = 'PHONY_PCT', default = 20, type = int,
    #                     help = 'how often a robot should play a phony (only applies when --phonies==2')
    parser.add_argument('--use-gtk', dest = 'USE_GTK', default = False, action = 'store_true',
                        help = 'run games using gtk instead of ncurses')
    parser.add_argument('--with-save-on-close', dest = 'NO_SKIP_CLEANUP', default = False, action = 'store_true',
                        help = 'Tell linux client to shut down/save dutil on close (unlike Android)')

    # parser.add_argument('--dup-pct', dest = 'DUP_PCT', default = 0, type = int,
    #                     help = 'this fraction played in duplicate mode')

    parser.add_argument('--game-dict', dest = 'DICTS', action = 'append', default = [])

    parser.add_argument('--devs-counts', dest = 'DEVS_COUNTS',
                        default = ":".join([str(pair[1]) for pair in g_CONSTS.NDEVS_PCTS]),
                        help = 'Odds of a game having 2, 3, or 4 players')

    # parser.add_argument('--robots-all-same-iq', dest = 'IQS_SAME', default = False,
    #                     action = 'store_true', help = 'give all robots the same IQ')

    # parser.add_argument('--min-run', dest = 'MINRUN', type = int, default = 2,
    #                     help = 'Keep each run alive at least this many seconds')
    # #     echo "    [--new-app <path/to/app]                                \\" >&2
    # #     echo "    [--new-app-args [arg*]]  # passed only to new app       \\" >&2
    # #     echo "    [--num-rooms <int>]                                     \\" >&2
    # #     echo "    [--old-app <path/to/app]*                               \\" >&2
    # parser.add_argument('--one-per', dest = 'ONEPER', default = False,
    #                     action = 'store_true', help = 'force one player per device')
    parser.add_argument('--resign-pct', dest = 'RESIGN_PCT', default = 0, type = int, \
                        help = 'Odds of resigning [0..999]')
    parser.add_argument('--seed', type = int, dest = 'SEED', default = 0)
    # #     echo "    [--send-chat <interval-in-seconds>                      \\" >&2
    # #     echo "    [--udp-incr <pct>]                                      \\" >&2
    # #     echo "    [--udp-start <pct>]      # default: $UDP_PCT_START                 \\" >&2
    # #     echo "    [--undo-pct <int>]                                      \\" >&2

    parser.add_argument('--undo-pct', dest = 'UNDO_PCT', default = 0, type = int,
                        help='odds (0 <= n <= 1000) of undoing, per second')
    parser.add_argument('--trade-pct', dest = 'TRADE_PCT', default = 10, type = int,
                        help='what percent of moves will trade tiles')
    parser.add_argument('--sub7-trades-pct', dest = 'SUB7_TRADES_PCT', default = 10, type=int)

    parser.add_argument('--dup-mode-pct', dest = 'DUP_MODE_PCT', default = 25, type=int,
                        help='odds of a new game being in duplicate mode')

    parser.add_argument('--bad-invite-pct', dest = 'BAD_INVITE_PCT', default = 0, type=int,
                        help='What pct (0..99) of MQTT invitations will be to non-existant devices')

    # Inviting to new games is done in one of three ways. New games
    # with new players involve an out-of-app process like sending an
    # email with a URL. After that, once a remote player is "known",
    # known-player invitation uses info in the KnownPlayer
    # data. Finally, rematches work with the information in the
    # current game's addressing.
    parser.add_argument('--invite-pcts', dest = 'INVITE_PCTS', default = '33:33:33', 
                        help='Odds of inviting each of 3 ways: {}' \
                        .format(':'.join([pair[0] for pair in g_CONSTS.INVITE_HOW_PCTS])))

    parser.add_argument('--timer-seconds', dest='TIMER_SECS', default=10, type=int,
                        help='Enable game timer with game this many seconds long')
    parser.add_argument('--min-app-life', dest='MIN_APP_LIFE', default=15, type=int,
                        help='Minimum number of seconds app will run after each launch')

    parser.add_argument('--with-sms', dest = 'WITH_SMS', action = 'store_true', default=gIsTermux)
    parser.add_argument('--without-sms', dest = 'WITH_SMS', default=False, action='store_false')
    # parser.add_argument('--sms-fail-pct', dest = 'SMS_FAIL_PCT', default = 0, type = int)

    parser.add_argument('--with-bt', dest = 'WITH_BT', default = True, action = 'store_true')
    parser.add_argument('--without-bt', dest = 'WITH_BT', action = 'store_false')
    parser.add_argument('--with-mqtt', dest = 'WITH_MQTT', default = not gIsTermux, action = 'store_true')
    parser.add_argument('--without-mqtt', dest = 'WITH_MQTT', action = 'store_false')
    parser.add_argument('--mqtt-port', dest = 'MQTT_PORT', default = 1883 )
    parser.add_argument('--mqtt-host', dest = 'MQTT_HOST', default = os.environ.get('MQTT_HOST'))

    parser.add_argument('--force-tray', dest = 'TRAY_SIZE', default = 0, type = int,
                        help = 'Always this many tiles per tray')
    parser.add_argument('--board-size-min', dest = 'BOARD_SIZE_MIN', type = int, default = 15,
                        help = 'give boards at least this many rows and columns')
    parser.add_argument('--board-size-max', dest = 'BOARD_SIZE_MAX', type = int, default = 15,
                        help = 'give boards no more than this many rows and columns')

    parser.add_argument('--rematch-level', dest = 'REMATCH_LEVEL', type = int, default = 0,
                        help = 'rematch games down to this ancestry/depth')
    parser.add_argument('--rematch-order', dest = 'REMATCH_ORDER', type = str, default = None,
                        help = f'order rematched games one of these ways: {g_CONSTS.ROS}')
    dflt = ':'.join([str(tpl[1]) for tpl in g_CONSTS.REMATCH_PCTS])
    vals = ':'.join([f'<{tpl[0]}>' for tpl in g_CONSTS.REMATCH_PCTS])
    parser.add_argument('--rematch-pcts', dest = 'REMATCH_PCTS', default = dflt,
                        help = f'what percent of games will rematch at game end (fmt {vals})')

    # We don't want both of these set; that's user error
    assert not (os.environ.get('DISCON_COREPAT') and os.environ.get('DISCON_CORECTLPAT'))
    envpat = 'DISCON_COREPAT'
    parser.add_argument('--core-pat', dest = 'CORE_PAT', default = os.environ.get(envpat),
                        help = "pattern for core files that should stop the script " \
                        + f'(default from env {envpat})' )
    envpat = 'DISCON_CORECTLPAT'
    parser.add_argument('--corectl-pat', dest = 'CORECTL_PAT', default = os.environ.get(envpat),
                        help = "pattern for coredumpctl files that should stop the script " \
                        + f"(default from env {envpat})")

    parser.add_argument('--with-valgrind', dest = 'VALGRIND', default = False,
                        action = 'store_true')

    parser.add_argument('--debug', dest='VERBOSE', default=False, action='store_true',
                        help='log stuff')
    parser.add_argument('--open-on-exit', dest = 'OPEN_ON_EXIT', default = False,
                        action = 'store_true', help='Open devs in gtk app when finished')
    parser.add_argument('--no-reuse-dbs', dest = 'REUSE_DBS', default = True,
                        action = 'store_false', help='Don\'t reuse device dbs on startup')

    return parser

def parseArgs():
    args = mkParser().parse_args()
    assignDefaults(args)
    print(args)
    return args
    # print(options)

DIRS = ['obj_linux_memdbg_curses', 'obj_linux_memdbg']

def verifyApp(path):
    if not os.path.exists(path):
        app = os.path.basename(path)
        for dir in DIRS:
            path = f'./{dir}/{app}'
            if os.path.exists(path): break
    return path

def assignDefaults(args):
    if len(args.DICTS) == 0: args.DICTS.append('CollegeEng_2to8.xwd')
    args.APP_NEW = verifyApp(args.APP_NEW)
    args.APP_OLD = verifyApp(args.APP_OLD)
    assert 1 == (args.BOARD_SIZE_MAX % 2)
    assert 1 == (args.BOARD_SIZE_MIN % 2)
    assert args.BOARD_SIZE_MAX >= args.BOARD_SIZE_MIN
    assert args.BOARD_SIZE_MIN >= 11
    assert args.BOARD_SIZE_MAX <= 23

def setErr(msg):
    global gErr
    if gErr: print(f'gErr already set: {gErr}')
    gErr = msg
    gEvent.set()

def termHandler(signum, frame):
    setErr('termHandler() called')

def printError(msg): print(f'ERROR: {msg}')

def initLogs(args):
    scriptName = os.path.splitext(os.path.basename(sys.argv[0]))[0]
    global g_STATEDIR
    g_STATEDIR = scriptName + '_state'
    dir = Path(g_STATEDIR)
    for file in dir.glob('*.sock'):
        file.unlink(missing_ok=True)

    if not args.REUSE_DBS and dir.exists():
        tmpdir = tempfile.gettempdir()
        shutil.move(g_STATEDIR, f'{tmpdir}/{g_STATEDIR}_{os.getpid()}')
    dir.mkdir(exist_ok=True)

    logfilepath = f'{g_STATEDIR}/{scriptName}_logs.txt'
    global g_LOGFILE
    g_LOGFILE = open(logfilepath, 'w')

    phoneFile = Path(g_STATEDIR, g_CONSTS.PHONE_FILE)
    if not phoneFile.exists():
        prefix = f'{random.randint(0, 0xFFFFFFFF):08X}'
        print(f'adding new phone file; prefix: {prefix}')
        with open(phoneFile, 'w') as fil:
            fil.write(f'{prefix}\n')

def on_connect(client, userdata, flags, rc, properties):
    topic = gMQTTConnState['topic']
    # print(f'subscribing to {topic}')
    res = client.subscribe(topic)

def on_disconnect(client, userdata, disconnect_flags, rc, properties):
    args = userdata
    log(args, f"Unexpected disconnect! Return code: {rc}")
    assert client == gMQTTConnState['client']
    gMQTTConnState['client'] = None

# def on_subscribe(client, userdata, mid, reason_code_list, properties):
#     print('on_subscribe()')

def on_message(client, userdata, message):
    payload = json.loads(message.payload)
    with gMQTTConnState['connLock']:
        # gMQTTConnState['lastSend'] = datetime.fromisoformat(payload['ts'])
        gMQTTConnState['lastSend'] = payload['ts']

def tryConnMQTT(args):
    if gMQTTConnState['client']: return                    # we're good
    if not gMQTTConnState['canWork']: return

    err = None
    username = os.environ.get('MQTT_USER')
    password = os.environ.get('MQTT_PASS')
    if not username:
        err = 'mqtt username not set'
    elif not password:
        err = 'mqtt password not set'
    elif not args.MQTT_HOST:
        err = 'MQTT_HOST unset'
    if err:
        print(f'*** {err}; not testing for connection ***')
        gMQTTConnState['canWork'] = False
        return

    try:
        client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2, userdata=args)

        client.username_pw_set(username=username, password=password)
        client.on_connect = on_connect
        client.on_disconnect = on_disconnect
        # client.on_subscribe = on_subscribe
        client.on_message = on_message

        client.connect(args.MQTT_HOST)

        client.loop_start()

        gMQTTConnState['client'] = client
    except Exception as ex:
        log(args, f'tryConnMQTT(): exception: {ex}')

def checkMQTTConn():
    if client := gMQTTConnState.get('client'):
        payload = { 'ts': gTickCount } # datetime.now().isoformat() }
        outload = json.dumps(payload)
        client.publish(gMQTTConnState['topic'], payload=outload,
                       qos=0, retain=False)

def main():
    startTime = datetime.now()
    signal.signal(signal.SIGINT, termHandler)

    args = parseArgs()
    global g_SHOW_PARENT
    g_SHOW_PARENT = g_CONSTS.SHOW_PARENT and 0 < args.REMATCH_LEVEL
    initLogs(args)
    nCores = countCores(args)

    if args.SEED: random.seed(args.SEED)
    # Hack: old files confuse things. Remove is simple fix good for now
    if args.WITH_SMS:
        tmpdir = tempfile.gettempdir()
        try: rmtree(f'{tmpdir}/xw_sms')
        except: None

    Device.setup()
    for dev in build_devs(args):
        dev.start()
    print(f'Started {gDevCount} device threads...')

    global gTickCount
    while not gErr:
        setCalled = gEvent.wait(1)

        if gTickCount % 5 == 0:        # try every five seconds
            tryConnMQTT(args)
            checkMQTTConn()

        if not nCores == countCores(args):
            print('core file count increased; SHOULD BE exiting')
            setErr('core file count increased; exiting')
            break

        gTickCount += 1
        connChar = '.'
        with gMQTTConnState['connLock']:
            if lastSend := gMQTTConnState.get('lastSend'):
                diff = gTickCount - lastSend # now!!
                if diff > 10: #timedelta(seconds=10):
                    connChar = '-'
                else: connChar = '+'
        print(connChar, end='', flush=True)
        if 0 != gTickCount % 10:
            continue
        print(' ', end='')

        if setCalled: gEvent.clear()
        with gLock:
            if 0 == gDevCount:
                print('All devices finished successfully')
                break

        lastChange = Device.printStatus(args.STATUS_STEPS, args.VERBOSE)
        if gTickCount - lastChange > args.NO_CHANGE_SECS:
            setErr(f'exiting because no change in {args.NO_CHANGE_SECS} seconds')

    if gErr: print(f'exiting with error: {gErr}')

    print(f'Known players: {Device._kps}')
    for dev in Device.getAll():
        print(f'stats for {dev.hostName}: {dev.stats()}')

    elapsed = str(datetime.now() - startTime).split('.')[0]
    print(f'played {gGamesMade} games in {elapsed} ({gTickCount} ticks)')

    if g_LOGFILE: g_LOGFILE.close()

    if args.OPEN_ON_EXIT: openOnExit(args)

    if gErr: code = 1
    else: code = 0
    exit(code)

##############################################################################
if __name__ == '__main__':
    main()
