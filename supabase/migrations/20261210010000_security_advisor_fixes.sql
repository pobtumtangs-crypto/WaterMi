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
