-- WaterMI board live readings (no Blynk, no extra server)
-- The ESP32-C3 board posts straight to Supabase by calling board_report() with the public anon key.
-- The function checks the board's secret key (stored only as a SHA-256 hash) and updates the linked plant.
-- The web keeps reading plants.sensors / sensors_updated_at as before, so the dashboard shows the data.

ALTER TABLE plants ADD COLUMN IF NOT EXISTS board_id TEXT;
ALTER TABLE plants ADD COLUMN IF NOT EXISTS board_key_hash TEXT;
ALTER TABLE plants ADD COLUMN IF NOT EXISTS board_seen_at TIMESTAMPTZ;
ALTER TABLE plants ADD COLUMN IF NOT EXISTS board_interval_min SMALLINT;
ALTER TABLE plants ADD COLUMN IF NOT EXISTS board_battery_v REAL;
ALTER TABLE plants ADD COLUMN IF NOT EXISTS board_battery_pct SMALLINT;

ALTER TABLE plants DROP CONSTRAINT IF EXISTS plants_board_id_chk;
ALTER TABLE plants ADD CONSTRAINT plants_board_id_chk
  CHECK (board_id IS NULL OR board_id ~ '^WM-[0-9A-F]{6}$');

ALTER TABLE plants DROP CONSTRAINT IF EXISTS plants_board_key_hash_chk;
ALTER TABLE plants ADD CONSTRAINT plants_board_key_hash_chk
  CHECK (board_key_hash IS NULL OR board_key_hash ~ '^[0-9a-f]{64}$');

ALTER TABLE plants DROP CONSTRAINT IF EXISTS plants_board_interval_chk;
ALTER TABLE plants ADD CONSTRAINT plants_board_interval_chk
  CHECK (board_interval_min IS NULL OR board_interval_min BETWEEN 1 AND 240);

-- One board can feed only one plant
CREATE UNIQUE INDEX IF NOT EXISTS idx_plants_board_id ON plants(board_id) WHERE board_id IS NOT NULL;

CREATE OR REPLACE FUNCTION public.board_report(
  p_board_id TEXT,
  p_board_key TEXT,
  p_temperature DOUBLE PRECISION DEFAULT NULL,
  p_humidity DOUBLE PRECISION DEFAULT NULL,
  p_light DOUBLE PRECISION DEFAULT NULL,
  p_soil DOUBLE PRECISION DEFAULT NULL,
  p_battery_v DOUBLE PRECISION DEFAULT NULL,
  p_battery_pct INTEGER DEFAULT NULL,
  p_interval_min INTEGER DEFAULT NULL
)
RETURNS TEXT
LANGUAGE plpgsql
SECURITY DEFINER
SET search_path = public, extensions
AS $$
DECLARE
  v_plant UUID;
  v_seen TIMESTAMPTZ;
  v_ok_t BOOLEAN := COALESCE(p_temperature BETWEEN -40 AND 80, FALSE);
  v_ok_h BOOLEAN := COALESCE(p_humidity BETWEEN 0 AND 100, FALSE);
  v_ok_l BOOLEAN := COALESCE(p_light BETWEEN 0 AND 200000, FALSE);
  v_ok_s BOOLEAN := COALESCE(p_soil BETWEEN 0 AND 100, FALSE);
BEGIN
  IF p_board_id IS NULL OR p_board_id !~ '^WM-[0-9A-F]{6}$'
     OR p_board_key IS NULL OR length(p_board_key) <> 10 THEN
    RETURN 'bad_request';
  END IF;

  SELECT id, board_seen_at INTO v_plant, v_seen
    FROM plants
   WHERE board_id = p_board_id
     AND board_key_hash = encode(digest(p_board_key, 'sha256'), 'hex');

  IF v_plant IS NULL THEN
    RETURN 'not_linked';
  END IF;

  -- Basic flood guard: at most one report every 20 s per board
  IF v_seen IS NOT NULL AND v_seen > NOW() - INTERVAL '20 seconds' THEN
    RETURN 'too_soon';
  END IF;

  UPDATE plants SET
    sensors = jsonb_build_object(
      'temperature',  jsonb_build_object('connected', v_ok_t, 'value', CASE WHEN v_ok_t THEN round(p_temperature::numeric, 1) END, 'unit', '°C'),
      'humidity',     jsonb_build_object('connected', v_ok_h, 'value', CASE WHEN v_ok_h THEN round(p_humidity::numeric, 1) END, 'unit', '%'),
      'soilMoisture', jsonb_build_object('connected', v_ok_s, 'value', CASE WHEN v_ok_s THEN round(p_soil::numeric, 1) END, 'unit', '%'),
      'light',        jsonb_build_object('connected', v_ok_l, 'value', CASE WHEN v_ok_l THEN round(p_light::numeric, 1) END, 'unit', 'lux')
    ),
    sensors_updated_at = NOW(),
    board_seen_at = NOW(),
    board_battery_v = CASE WHEN p_battery_v BETWEEN 0 AND 6 THEN p_battery_v END,
    board_battery_pct = CASE WHEN p_battery_pct BETWEEN 0 AND 100 THEN p_battery_pct END,
    board_interval_min = CASE WHEN p_interval_min BETWEEN 1 AND 240 THEN p_interval_min ELSE board_interval_min END
  WHERE id = v_plant;

  RETURN 'ok';
END;
$$;

REVOKE ALL ON FUNCTION public.board_report(TEXT, TEXT, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, INTEGER, INTEGER) FROM PUBLIC;
GRANT EXECUTE ON FUNCTION public.board_report(TEXT, TEXT, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, INTEGER, INTEGER) TO anon, authenticated;
