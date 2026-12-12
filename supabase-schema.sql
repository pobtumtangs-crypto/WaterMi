-- Supabase Database Schema for WaterMI
-- Synchronized with supabase/migrations/ (preferred source of truth via `supabase db push`)

-- Enable extensions
CREATE EXTENSION IF NOT EXISTS "pgcrypto";

-- Plants table
CREATE TABLE IF NOT EXISTS plants (
  id UUID PRIMARY KEY DEFAULT gen_random_uuid(),
  user_id UUID NOT NULL REFERENCES auth.users(id) ON DELETE CASCADE,
  name TEXT NOT NULL CHECK (length(trim(name)) BETWEEN 1 AND 80),
  species TEXT CHECK (species IS NULL OR length(species) <= 120),
  location TEXT CHECK (location IS NULL OR length(location) <= 120),
  notes TEXT CHECK (notes IS NULL OR length(notes) <= 2000),
  water_every_days INTEGER NOT NULL DEFAULT 3 CHECK (water_every_days BETWEEN 1 AND 365),
  last_watered TIMESTAMPTZ NOT NULL DEFAULT NOW(),
  created_at TIMESTAMPTZ NOT NULL DEFAULT NOW(),
  sensors JSONB DEFAULT '{}'::jsonb CHECK (
    sensors IS NULL
    OR (jsonb_typeof(sensors) = 'object' AND pg_column_size(sensors) <= 4096)
  ),
  sensors_updated_at TIMESTAMPTZ,
  blynk_token TEXT CHECK (blynk_token IS NULL OR length(blynk_token) <= 512),
  blynk_server TEXT CHECK (
    blynk_server IS NULL
    OR blynk_server = ''
    OR blynk_server ~* '^https://((ny3|fra1|sgp1|lon1|blr1)\.)?blynk\.cloud$'
  )
);

-- Checkups table
CREATE TABLE IF NOT EXISTS checkups (
  id UUID PRIMARY KEY DEFAULT gen_random_uuid(),
  plant_id UUID NOT NULL REFERENCES plants(id) ON DELETE CASCADE,
  user_id UUID NOT NULL REFERENCES auth.users(id) ON DELETE CASCADE,
  date TIMESTAMPTZ NOT NULL DEFAULT NOW(),
  photo TEXT NOT NULL CHECK (photo ~* '^[0-9a-f-]{36}/[0-9a-f-]{36}\.(jpg|png|webp)$'),
  note TEXT CHECK (note IS NULL OR length(note) <= 2000),
  health_score INTEGER NOT NULL CHECK (health_score BETWEEN 0 AND 100),
  status TEXT NOT NULL CHECK (status IN ('healthy', 'needs_attention', 'critical')),
  report JSONB NOT NULL CHECK (jsonb_typeof(report) = 'object' AND pg_column_size(report) <= 65536),
  created_at TIMESTAMPTZ NOT NULL DEFAULT NOW()
);

-- Persistent session revocation table (survives restarts/redeployments)
CREATE TABLE IF NOT EXISTS revoked_sessions (
  token_hash TEXT PRIMARY KEY CHECK (token_hash ~ '^[0-9a-f]{64}$'),
  user_id UUID NOT NULL REFERENCES auth.users(id) ON DELETE CASCADE,
  expires_at TIMESTAMPTZ NOT NULL,
  created_at TIMESTAMPTZ NOT NULL DEFAULT NOW()
);

-- Indexes for performance
CREATE INDEX IF NOT EXISTS idx_plants_user_id ON plants(user_id);
CREATE INDEX IF NOT EXISTS idx_plants_user_created ON plants(user_id, created_at);
CREATE INDEX IF NOT EXISTS idx_checkups_plant_id ON checkups(plant_id);
CREATE INDEX IF NOT EXISTS idx_checkups_user_id ON checkups(user_id);
CREATE INDEX IF NOT EXISTS idx_checkups_plant_date ON checkups(plant_id, date);
CREATE INDEX IF NOT EXISTS idx_revoked_sessions_user_id ON revoked_sessions(user_id);
CREATE INDEX IF NOT EXISTS idx_revoked_sessions_expires_at ON revoked_sessions(expires_at);

-- Ownership immutability triggers
CREATE OR REPLACE FUNCTION prevent_ownership_reassignment()
RETURNS TRIGGER AS $$
BEGIN
  IF NEW.user_id IS DISTINCT FROM OLD.user_id THEN
    RAISE EXCEPTION 'user_id is immutable';
  END IF;
  IF TG_TABLE_SCHEMA = 'public' AND TG_TABLE_NAME = 'checkups' THEN
    IF NEW.plant_id IS DISTINCT FROM OLD.plant_id THEN
      RAISE EXCEPTION 'plant_id is immutable';
    END IF;
  END IF;
  RETURN NEW;
END;
$$ LANGUAGE plpgsql;

DROP TRIGGER IF EXISTS trg_plants_immutable_owner ON plants;
CREATE TRIGGER trg_plants_immutable_owner
  BEFORE UPDATE ON plants
  FOR EACH ROW
  EXECUTE FUNCTION prevent_ownership_reassignment();

DROP TRIGGER IF EXISTS trg_checkups_immutable_owner ON checkups;
CREATE TRIGGER trg_checkups_immutable_owner
  BEFORE UPDATE ON checkups
  FOR EACH ROW
  EXECUTE FUNCTION prevent_ownership_reassignment();

-- Row Level Security (RLS) Policies
ALTER TABLE plants ENABLE ROW LEVEL SECURITY;
ALTER TABLE checkups ENABLE ROW LEVEL SECURITY;
ALTER TABLE revoked_sessions ENABLE ROW LEVEL SECURITY;

-- Plants policies
DROP POLICY IF EXISTS "Users can view their own plants" ON plants;
CREATE POLICY "Users can view their own plants"
  ON plants FOR SELECT TO authenticated
  USING (auth.uid() = user_id);

DROP POLICY IF EXISTS "Users can insert their own plants" ON plants;
CREATE POLICY "Users can insert their own plants"
  ON plants FOR INSERT TO authenticated
  WITH CHECK (auth.uid() = user_id);

DROP POLICY IF EXISTS "Users can update their own plants" ON plants;
CREATE POLICY "Users can update their own plants"
  ON plants FOR UPDATE TO authenticated
  USING (auth.uid() = user_id)
  WITH CHECK (auth.uid() = user_id);

DROP POLICY IF EXISTS "Users can delete their own plants" ON plants;
CREATE POLICY "Users can delete their own plants"
  ON plants FOR DELETE TO authenticated
  USING (auth.uid() = user_id);

-- Checkups policies
DROP POLICY IF EXISTS "Users can view their own checkups" ON checkups;
CREATE POLICY "Users can view their own checkups"
  ON checkups FOR SELECT TO authenticated
  USING (auth.uid() = user_id);

DROP POLICY IF EXISTS "Users can insert their own checkups" ON checkups;
CREATE POLICY "Users can insert their own checkups"
  ON checkups FOR INSERT TO authenticated
  WITH CHECK (
    auth.uid() = user_id AND EXISTS (
      SELECT 1 FROM plants WHERE plants.id = checkups.plant_id AND plants.user_id = auth.uid()
    )
  );

DROP POLICY IF EXISTS "Users can update their own checkups" ON checkups;
CREATE POLICY "Users can update their own checkups"
  ON checkups FOR UPDATE TO authenticated
  USING (auth.uid() = user_id)
  WITH CHECK (
    auth.uid() = user_id AND EXISTS (
      SELECT 1 FROM plants WHERE plants.id = checkups.plant_id AND plants.user_id = auth.uid()
    )
  );

DROP POLICY IF EXISTS "Users can delete their own checkups" ON checkups;
CREATE POLICY "Users can delete their own checkups"
  ON checkups FOR DELETE TO authenticated
  USING (auth.uid() = user_id);

-- Revoked sessions policies
DROP POLICY IF EXISTS "Users can view their own revoked sessions" ON revoked_sessions;
CREATE POLICY "Users can view their own revoked sessions"
  ON revoked_sessions FOR SELECT TO authenticated
  USING (auth.uid() = user_id);

DROP POLICY IF EXISTS "Users can revoke their own sessions" ON revoked_sessions;
CREATE POLICY "Users can revoke their own sessions"
  ON revoked_sessions FOR INSERT TO authenticated
  WITH CHECK (auth.uid() = user_id);

DROP POLICY IF EXISTS "Users can prune their own revoked sessions" ON revoked_sessions;
CREATE POLICY "Users can prune their own revoked sessions"
  ON revoked_sessions FOR DELETE TO authenticated
  USING (auth.uid() = user_id);

-- Storage bucket for plant photos
INSERT INTO storage.buckets (id, name, public, file_size_limit, allowed_mime_types)
VALUES ('plant-photos', 'plant-photos', false, 10485760, ARRAY['image/jpeg', 'image/png', 'image/webp'])
ON CONFLICT (id) DO UPDATE SET
  public = EXCLUDED.public,
  file_size_limit = EXCLUDED.file_size_limit,
  allowed_mime_types = EXCLUDED.allowed_mime_types;

-- Storage policies
DROP POLICY IF EXISTS "Users can upload their own photos" ON storage.objects;
CREATE POLICY "Users can upload their own photos"
  ON storage.objects FOR INSERT TO authenticated
  WITH CHECK (
    bucket_id = 'plant-photos'
    AND auth.uid()::text = (storage.foldername(name))[1]
    AND name ~* ('^' || auth.uid()::text || '/[0-9a-f-]{36}\.(jpg|png|webp)$')
  );

DROP POLICY IF EXISTS "Users can view their own photos" ON storage.objects;
CREATE POLICY "Users can view their own photos"
  ON storage.objects FOR SELECT TO authenticated
  USING (
    bucket_id = 'plant-photos'
    AND auth.uid()::text = (storage.foldername(name))[1]
  );

DROP POLICY IF EXISTS "Users can delete their own photos" ON storage.objects;
CREATE POLICY "Users can delete their own photos"
  ON storage.objects FOR DELETE TO authenticated
  USING (
    bucket_id = 'plant-photos'
    AND auth.uid()::text = (storage.foldername(name))[1]
  );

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

-- Fixes for the Supabase Security Advisor warnings (10 Dec 2026)
-- Safe to run more than once.

-- 1. function_search_path_mutable: pin the trigger function's search_path.
--    It only uses NEW / OLD / TG_TABLE_NAME, so an empty search_path is enough.
ALTER FUNCTION public.prevent_ownership_reassignment() SET search_path = '';

-- 2. authenticated_security_definer_function_executable: only the boards call
--    board_report(), and they use the anon key. Signed-in users never need it.
REVOKE EXECUTE ON FUNCTION public.board_report(TEXT, TEXT, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, INTEGER, INTEGER) FROM authenticated;

-- 3. anon_security_definer_function_executable: INTENTIONAL, kept.
--    WaterMI boards post readings with the public anon key. The function checks
--    the board's secret key (stored only as a SHA-256 hash), updates only the
--    plant linked to that board, validates every value's range and accepts at
--    most one report per 20 s per board.
COMMENT ON FUNCTION public.board_report(TEXT, TEXT, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, DOUBLE PRECISION, INTEGER, INTEGER) IS
  'Called by WaterMI boards with the anon key (intentional SECURITY DEFINER). Verifies the board key hash and updates only the linked plant.';

-- 4. auth_rls_initplan (performance): evaluate auth.uid() once per query, not per row.
--    ALTER POLICY keeps each policy's command (SELECT/INSERT/...) and role (TO authenticated);
--    only the expressions change. Same rules as the 20261128000000 security_hardening migration.
ALTER POLICY "Users can view their own plants" ON public.plants
  USING ((select auth.uid()) = user_id);
ALTER POLICY "Users can insert their own plants" ON public.plants
  WITH CHECK ((select auth.uid()) = user_id);
ALTER POLICY "Users can update their own plants" ON public.plants
  USING ((select auth.uid()) = user_id)
  WITH CHECK ((select auth.uid()) = user_id);
ALTER POLICY "Users can delete their own plants" ON public.plants
  USING ((select auth.uid()) = user_id);

ALTER POLICY "Users can view their own checkups" ON public.checkups
  USING ((select auth.uid()) = user_id);
ALTER POLICY "Users can insert their own checkups" ON public.checkups
  WITH CHECK (
    (select auth.uid()) = user_id AND EXISTS (
      SELECT 1 FROM public.plants WHERE plants.id = checkups.plant_id AND plants.user_id = (select auth.uid())
    )
  );
ALTER POLICY "Users can update their own checkups" ON public.checkups
  USING ((select auth.uid()) = user_id)
  WITH CHECK (
    (select auth.uid()) = user_id AND EXISTS (
      SELECT 1 FROM public.plants WHERE plants.id = checkups.plant_id AND plants.user_id = (select auth.uid())
    )
  );
ALTER POLICY "Users can delete their own checkups" ON public.checkups
  USING ((select auth.uid()) = user_id);

ALTER POLICY "Users can view their own revoked sessions" ON public.revoked_sessions
  USING ((select auth.uid()) = user_id);
ALTER POLICY "Users can revoke their own sessions" ON public.revoked_sessions
  WITH CHECK ((select auth.uid()) = user_id);
ALTER POLICY "Users can prune their own revoked sessions" ON public.revoked_sessions
  USING ((select auth.uid()) = user_id);

