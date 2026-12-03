;; -*- lexical-binding: t; -*-

(require 'flymake)
(require 'n00b-mode)

(defvar n00b-check-arguments nil)

(defvar-local n00b-flymake--process nil)

(defconst n00b-flymake--types
  '(("error" . :error) ("warning" . :warning) ("note" . :note)))

(defun n00b-flymake--region (source line col width)
  (with-current-buffer source
    (save-excursion
      (save-restriction
        (widen)
        (goto-char (point-min))
        (if (not (zerop (forward-line (1- line))))
            (flymake-diag-region source line)
          (let* ((eol (line-end-position))
                 (beg (min (+ (point) (max 0 (1- col))) eol))
                 (end (min (+ beg (max 1 (or width 1))) eol)))
            (if (< beg end)
                (cons beg end)
              (flymake-diag-region source line))))))))

(defun n00b-flymake--parse (source files)
  (let ((header (concat "^\\(?:" (mapconcat #'regexp-quote files "\\|") "\\)"
                        ":\\([0-9]+\\):\\([0-9]+\\): "
                        "\\(error\\|warning\\|note\\): \\(.*\\)$"))
        diagnostics)
    (goto-char (point-min))
    (while (re-search-forward header nil t)
      (let ((line (string-to-number (match-string 1)))
            (col (string-to-number (match-string 2)))
            (type (cdr (assoc (match-string 3) n00b-flymake--types)))
            (text (match-string 4))
            (limit (save-excursion
                     (forward-line 1)
                     (if (re-search-forward "^[^ \t\n]" nil t)
                         (match-beginning 0)
                       (point-max))))
            width)
        (forward-line 1)
        (while (< (point) limit)
          (cond ((and (not width) (looking-at "^ +| *\\(\\^+\\)"))
                 (setq width (- (match-end 1) (match-beginning 1))))
                ((looking-at "^ +\\(\\(?:help\\|note\\): .*\\)$")
                 (setq text (concat text "\n" (match-string 1)))))
          (forward-line 1))
        (let ((region (n00b-flymake--region source line col width)))
          (when region
            (push (flymake-make-diagnostic source (car region) (cdr region)
                                           type text)
                  diagnostics)))))
    (nreverse diagnostics)))

(defun n00b-flymake-backend (report-fn &rest _)
  (unless (executable-find n00b-program)
    (error "Cannot find %s" n00b-program))
  (when (process-live-p n00b-flymake--process)
    (kill-process n00b-flymake--process))
  (let* ((source (current-buffer))
         (dir (file-name-as-directory
               (expand-file-name
                (if buffer-file-name
                    (file-name-directory buffer-file-name)
                  default-directory))))
         (temp (make-temp-file "n00b-flymake" t))
         (file (expand-file-name
                (file-name-nondirectory (or buffer-file-name "flymake.n"))
                temp))
         (default-directory dir)
         (process-environment (cons "NO_COLOR=1" process-environment)))
    (n00b-mode--write-buffer file)
    (setq n00b-flymake--process
          (make-process
           :name "n00b-flymake"
           :noquery t
           :connection-type 'pipe
           :buffer (generate-new-buffer " *n00b-flymake*")
           :command (append (list n00b-program "check" "--path" dir)
                            n00b-check-arguments
                            (list file))
           :sentinel
           (lambda (process _event)
             (when (memq (process-status process) '(exit signal))
               (unwind-protect
                   (cond
                    ((not (and (buffer-live-p source)
                               (eq process (buffer-local-value
                                            'n00b-flymake--process source))))
                     (flymake-log :debug "Canceling obsolete check %s" process))
                    (t
                     (with-current-buffer (process-buffer process)
                       (let ((diagnostics (n00b-flymake--parse
                                           source
                                           (delete-dups
                                            (list file (file-truename file))))))
                         (if (or diagnostics
                                 (zerop (process-exit-status process)))
                             (funcall report-fn diagnostics)
                           (funcall report-fn :panic
                                    :explanation
                                    (string-trim (buffer-string))))))))
                 (kill-buffer (process-buffer process))
                 (delete-directory temp t))))))))

(provide 'n00b-flymake)
