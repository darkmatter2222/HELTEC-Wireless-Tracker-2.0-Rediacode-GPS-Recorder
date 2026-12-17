import sys,os,runpy,hashlib,unittest,logging,urllib.request,io
from unittest.mock import patch
from pathlib import Path
import mongomock
from fastapi.testclient import TestClient

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'api'/'vega-tracker-ingest'))
import tracker_ingest_api as api

HEADER=b'timestampMs,uSvPerHour,cps,latitude,longitude,deviceId,speedKph,bearingDeg,altitudeM,hdop,event,accuracyM\r\n'
ROW=b'1700000000000,0.125000,7.300,34.0000000,-84.0000000,001122334455,12.00,0.0,222.0,1.00,,5.00\n'
def sha(data):
    return hashlib.sha256(data).hexdigest()

class Ingest(unittest.TestCase):
    def setUp(self):
        logging.disable(logging.CRITICAL)
        mongo = patch.object(api,'MongoClient',mongomock.MongoClient)
        mongo.start()
        self.addCleanup(mongo.stop)
        self.client = self.enterContext(TestClient(api.app)) if hasattr(self,'enterContext') else None
        if self.client is None:
            from contextlib import ExitStack
            stack=ExitStack()
            self.addCleanup(stack.close)
            self.client=stack.enter_context(TestClient(api.app))

    def post(self, data, code=200, digest=None, tracker='esp32-test'):
        r=self.client.post('/ingest/csv',content=data,headers={
            'X-Session-Id':'2023-11-14','X-Tracker-Id':tracker,'X-Firmware':'3.0-rc1',
            'X-Tracker-SHA256':sha(data) if digest is None else digest})
        self.assertEqual(r.status_code,code,r.text)
        self.assertEqual(r.headers.get('X-Tracker-Receipt'),sha(data) if code==200 else None)
        return r.json()

    def test_retry_after_lost_response(self):
        self.assertEqual(self.post(HEADER+ROW)['inserted'],1)
        self.assertEqual(self.post(HEADER+ROW)['duplicates'],1)
        self.assertEqual(api.app.state.samples.count_documents({}),1)

    def test_conflicting_same_timestamp(self):
        self.post(ROW)
        self.post(ROW.replace(b'7.300',b'9.300'),409)
        self.post(ROW,409,tracker='esp32-other')

    def test_partial_and_malformed(self):
        for body in [ROW[:-1],ROW+b'bad,row\n',ROW+ROW,ROW.replace(b'7.300',b'nan'),
                     ROW.replace(b'34.0',b'99.0'),ROW.replace(b'12.00',b'bad'),b'\n']:
            self.post(body,422)
        self.assertEqual(api.app.state.samples.count_documents({}),0)

    def test_digest(self):
        self.post(ROW,400,'0'*64)
        self.post(ROW,400,'')
        self.post(HEADER)

    def test_event(self):
        self.post(b'1700000000001,,,,,001122334455,,,,,GPS_LOST,\n')

    def test_commit_without_metadata(self):
        with patch.object(api.app.state.sessions,'update_one',side_effect=RuntimeError('injected')):
            self.post(ROW,500)
        self.post(ROW)
        self.assertEqual(api.app.state.sessions.find_one()['samples'],1)

    @unittest.skipUnless(os.getenv('TRACKER_FIXTURE'), 'run via qualify.py for native replay')
    def test_firmware_bytes(self):
        parts = Path(os.environ['TRACKER_FIXTURE']).read_bytes().split(bytes([0]))
        self.assertEqual(parts.pop(), b'')
        self.assertGreater(len(parts), 19)
        for i, chunk in enumerate(parts):
            self.post(chunk)
            if i == 18:
                self.assertEqual(self.post(chunk)['inserted'], 0)
        samples=list(api.app.state.samples.find().sort("timestampMs", 1))
        self.assertEqual([s['timestampMs'] for s in samples],
                         [1700000000000 + 1000*i for i in range(3600)])
        self.assertTrue(all(s['deviceId']=='001122334455' and s['cps']==7.3
                            and s['uSvPerHour']==0.125 and s['latitude']==34
                            and s['longitude']==-84 for s in samples))
        self.assertEqual(api.app.state.sessions.find_one()['samples'],3600)

    def test_existing_api_scripts_in_isolation(self):
        # Run both legacy smoke scripts with HTTP redirected to this in-process
        # client. Even recompute and purge can only affect the disposable mock.
        def request(req):
            if isinstance(req,str):
                req=urllib.request.Request(req)
            self.assertTrue(req.full_url.startswith('http://testserver/'))
            r=self.client.request(req.get_method(),req.full_url,content=req.data,headers=dict(req.header_items()))
            r.raise_for_status()
            stream=io.BytesIO(r.content)
            stream.status=r.status_code
            return stream
        with patch.dict(os.environ,TRACKER_TEST_API='http://testserver'), patch('urllib.request.urlopen',request):
            for path in ['test_api_ingest.py','test_api_recompute.py']:
                runpy.run_path(str(ROOT/'scripts'/path),run_name='__main__')

if __name__=='__main__':
    unittest.main(verbosity=2)
