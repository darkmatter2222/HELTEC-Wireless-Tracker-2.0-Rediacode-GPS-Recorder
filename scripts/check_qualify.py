"""Exercise the actual device runner without serial hardware or network I/O."""
from io import StringIO
import unittest
from unittest.mock import patch
import qualify
import car_check
from download_sessions import main as download

class FakeUSB:
    def __init__(self, **extra):
        self.state=dict(fw=qualify.VERSION, input=1, lost=0, sampleDrops=0, diskDrops=0,
                        recovery=0, storage=1, screen=0, events=0, uptime=5, dispatchMax=4,
                        display=1, painted=0, paintScreen=0, paintMs=15, paintMax=19,
                        composeUs=401, waitUs=10, spiUs=12800, pixels=12000, bootPoll=5, runPoll=6,
                        assocFail=0, fileFail=0, removeFail=0, failAt=0, failCycle=0,
                        failHttp=0, failStage="none", failTrace="none", stage="idle",
                        pollMax=6, uploaded=0, failed=0, ack=0, total=9000, http=0, enabled=1,
                        known=1, clean=0, cleanNet=1, review=0, retained=0, recorded=5, ble=4, fix=1,
                        minHeap=70000, largest=34000, pending=1, samples=0, journal=1, logLost=0, clipped=0, boot="abcdef00", elf="1234567890abcdef")
        self.state.update(extra)
        self.sent=[]

    def write(self, data):
        self.sent.append(data)
        if data==b'UITAP\n':
            self.state['events']+=1
            self.state['screen']=(self.state['screen']+1)%4
            self.state.update(painted=self.state['events'], paintScreen=self.state['screen'])
        if data==b'SYNC\n':
            self.state.update(ack=9000, http=200, uploaded=1, pending=0, clean=1)

    def readline(self):
        self.state['uptime']+=10
        return ('[DIAG] '+' '.join(f'{k}={v}' for k,v in self.state.items())+'\n').encode()

    def close(self):
        pass

class Runner(unittest.TestCase):
    @patch('qualify.time.sleep',return_value=None)
    def test_navigation(self,_):
        usb=FakeUSB()
        result=qualify.exercise(usb,1000,0,False,StringIO())
        self.assertEqual(result['last']['events'],1000)
        self.assertEqual(set(usb.sent),{b'UITAP\n',b'DIAG\n'})

    def test_delayed_completion(self):
        usb=FakeUSB()
        initial=usb.readline()
        usb.state.update(events=1,screen=1)
        queued=usb.readline()
        usb.state.update(painted=1,paintScreen=1)
        with patch.object(usb,"readline",side_effect=[initial,queued,usb.readline()]), patch("qualify.time.sleep"):
            result=qualify.exercise(usb,1,0,False,StringIO())
        self.assertEqual(result["timing"]["paintMs"]["p99"],15)

    @patch("qualify.time.sleep")
    def test_late_is_failure_after_collecting(self,_):
        metrics={}
        with self.assertRaisesRegex(RuntimeError,"timing"):
            qualify.exercise(FakeUSB(paintMs=101,paintMax=101),20,0,False,StringIO(),metrics)
        self.assertEqual(metrics["late"],20)
        self.assertEqual(metrics["paintMs"]["p100"],101)

    def test_timeout_stage(self):
        for events, stage in [(0,"dispatch"),(1,"display completion")]:
            usb=FakeUSB()
            with patch.object(usb,"write",side_effect=lambda data: usb.state.update(events=events) if data==b'UITAP\n' else None), \
                 patch("qualify.time.monotonic",side_effect=range(100)), patch("qualify.time.sleep"), \
                 self.assertRaisesRegex(RuntimeError,"missing "+stage):
                qualify.exercise(usb,1,0,False,StringIO())

    def test_partial_serial_reply(self):
        usb=FakeUSB()
        partial=f"[DIAG] fw={qualify.VERSION} uptime=12 screen=".encode()
        with patch.object(usb, "readline", side_effect=[partial, usb.readline()]):
            self.assertEqual(qualify.diagnostic(usb)["screen"],0)
        self.assertEqual(usb.sent,[b"DIAG\n"]*2)

    def test_filtered_evidence(self):
        usb=FakeUSB()
        log=StringIO()
        port=qualify.EvidencePort(usb,log)
        with patch.object(usb,"readline",side_effect=[
                b"[GPS] lat=private\n", b"[POST] trace=123\n",
                b"25,25,ACK,boot=ff seq=2\n", b"--- (100 bytes total) ---\n"]):
            self.assertTrue(port.journal())
        self.assertNotIn("private",log.getvalue())
        self.assertIn("trace=123",log.getvalue())
        self.assertIn("seq=2",log.getvalue())
        self.assertEqual(usb.sent,[b"LOG\n"])

    def test_upload(self):
        self.assertEqual(qualify.exercise(FakeUSB(),4,0,True,StringIO())['sync'],'verified')

    def test_false_success(self):
        for state in [dict(display=0),dict(failed=1),dict(pixels=0),dict(paintMax=101),dict(known=0),dict(retained=1),dict(fw='old'),dict(journal=0),dict(logLost=3),dict(clipped=1),dict(lost=1),dict(storage=0),dict(sampleDrops=1),
                      dict(recovery=1),dict(screen=4),dict(pending=0),dict(dispatchMax=101)]:
            with self.subTest(state=state), self.assertRaises(RuntimeError):
                qualify.exercise(FakeUSB(**state),1,0,True,StringIO())

    def test_arrival_without_sync(self):
        class Arrival(FakeUSB):
            delivered = []
            def readline(self):
                n=len(self.sent)
                if n==2:
                    self.state.update(failed=1,assocFail=1,failStage="association",stage="association",recorded=12)
                if n in (3,5):
                    cycle=n-1
                    self.delivered.append(dict(trace="abcdef00-00000002-00000001",cycle=str(cycle),net="1"))
                    self.state.update(stage="verified",clean=cycle,uploaded=(n-1)//2,pending=0)
                if n==4:
                    self.state.update(recorded=22)
                return super().readline()
        port=Arrival()
        with patch("car_check.time.sleep"), patch("car_check.check_delivery",return_value={"rows":10}):
            evidence=car_check.observe(port,None,1,10,2,StringIO(),True)
        self.assertEqual(len(evidence["proofs"]),2)
        self.assertEqual(set(port.sent),{b"DIAG\n"})

    def test_same_file_handoff(self):
        digest="a"*64
        lines = [
            f"[PARTIAL] trace=abcdef00-1-1 cycle=1 net=2 hash={digest} offset=1024 bytes=4096",
            f"[RESUME] trace=abcdef00-2-1 cycle=2 net=1 hash={digest} offset=2048 bytes=4096",
            f"[DELIVERED] trace=abcdef00-2-2 cycle=2 net=1 hash={digest} bytes=4096"]
        port=qualify.EvidencePort(FakeUSB(),StringIO())
        with patch.object(port.port,"readline",side_effect=[s.encode() for s in lines]):
            for _ in lines:
                port.readline()
        phone, home=port.checkpoints
        def resumed(items):
            return car_check.resumed_on_home(items,port.delivered[0],"abcdef00")
        self.assertTrue(resumed([phone,home]))
        self.assertFalse(resumed([home,phone]))
        for bad in [dict(net="2"),dict(hash="b"*64),dict(offset="1"),dict(offset="4096"),
                    dict(trace="bad-2"),dict(bytes="4000"),dict(cycle="1")]:
            self.assertFalse(resumed([phone,dict(home,**bad)]))

    def test_soak_cannot_pass_early(self):
        class Early(FakeUSB):
            def readline(self):
                if len(self.sent)==2:
                    self.state.update(recorded=11)
                if len(self.sent)==3:
                    self.delivered.append(dict(trace="abcdef00-2-1",cycle="2",net="1"))
                    self.state.update(clean=2,uploaded=1,pending=0)
                return super().readline()
        usb=Early()
        usb.delivered=[]
        with patch("car_check.time.sleep"), patch("car_check.time.monotonic",side_effect=range(100)), \
             patch("car_check.check_delivery",return_value={"rows":5}), self.assertRaises(TimeoutError):
            car_check.observe(usb,None,1,30,1,StringIO(),minimum=24)

    def test_reject_wrong_network_and_reset(self):
        class Wrong(FakeUSB):
            def readline(self):
                if len(self.sent)==2:
                    self.delivered.append(dict(trace="abcdef00-2-1",cycle="2",net="2"))
                    if reset:
                        self.state.update(boot="ffffff00")
                return super().readline()
        for reset in (True, False):
            usb=Wrong()
            usb.delivered=[]
            with patch("car_check.time.sleep"), self.assertRaisesRegex(RuntimeError,"reboot" if reset else "network"):
                car_check.observe(usb,None,1,10,1,StringIO())

    def test_idle_is_not_arrival(self):
        usb=FakeUSB()
        usb.delivered=[]
        with patch("car_check.time.sleep"), patch("car_check.time.monotonic",side_effect=range(100)):
            with self.assertRaises(TimeoutError):
                car_check.observe(usb,None,1,2,1,StringIO())

    def test_no_automatic_wipe(self):
        with patch('download_sessions.open_port',return_value=FakeUSB()), \
             patch('download_sessions.ls',return_value=[]), patch('download_sessions.wipe') as wipe:
            self.assertEqual(download([]),0)
            wipe.assert_not_called()

if __name__=='__main__':
    unittest.main(verbosity=2)
